/*
 * Palette-aware sprite compositing. A tagged ArtPixel names an interned
 * foreground/background pair. Resolving the pair is deferred until display,
 * since the two layers can be affected by different palette slots.
 */
#include "dn1.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLEND_TAG ((ArtPixel)1 << 31)
#define QUAD_TAG ((ArtPixel)1 << 30)
#define FLIP_Y ((ArtPixel)1 << 29)
#define QUAD_LIMIT (1u << 21)
#define BLEND_LIMIT (1u << 22)
#define MAX_BLEND_DEPTH 16384
#define BLEND_UNIT (1u << 24)
#define BLEND_CUTOFF 128

typedef struct {
    ArtPixel front, back;
    uint64_t hash;
    uint32_t next;
    uint32_t sample_w, sample_h;
    uint16_t depth;
    uint8_t used, marked;
} Blend;

static Blend *blends;
static uint32_t *buckets, capacity, used, recycled, new_blends;

extern const uint8_t art_default_palette[16];

typedef struct {
    ArtPixel *samples;
    uint64_t hash;
    uint32_t w, h;
    ArtAxis x, y;
    uint32_t next_free;
    int marked;
} SampleBlock;
/* IDs stay valid in display pages, snapshots and cached sprites. */
static SampleBlock *quads;
static uint32_t *quad_table, quad_count, quad_capacity;
static uint32_t free_quad, live_quads;
static int collect_samples;

static uint32_t quad_id(ArtPixel pixel) { return (uint32_t)(pixel >> 32) & 0xffffffu; }

static int axis_equals(ArtAxis a, ArtAxis b)
{
    return a.step == b.step && a.den == b.den && a.phase == b.phase;
}

static uint32_t quad_slot(const SampleBlock *q, const uint32_t *table, uint32_t mask)
{
    uint32_t slot = (uint32_t)(q->hash ^ (q->hash >> 32)) & mask;
    while (table[slot]) {
        const SampleBlock *match = &quads[table[slot] - 1];
        if (match->hash == q->hash && axis_equals(match->x, q->x) && axis_equals(match->y, q->y) &&
            !memcmp(match->samples, q->samples, (size_t)q->w * q->h * sizeof *q->samples)) break;
        slot = (slot + 1) & mask;
    }
    return slot;
}

static int grow_quads(void)
{
    uint32_t next = quad_capacity ? quad_capacity * 2 : 1024, i;
    uint32_t *table;
    SampleBlock *data;
    if (next > QUAD_LIMIT) return 0;
    table = (uint32_t *)calloc((size_t)next * 2, sizeof *table);
    if (!table) return 0;
    data = (SampleBlock *)realloc(quads, (size_t)next * sizeof *data);
    if (!data) { free(table); return 0; }
    quads = data;
    for (i = 0; i < quad_count; i++)
        table[quad_slot(&quads[i], table, next * 2 - 1)] = i + 1;
    free(quad_table);
    quad_table = table;
    quad_capacity = next;
    return 1;
}

static uint64_t common_axis(unsigned a, unsigned b)
{
    unsigned x = a, y = b;
    while (y) { unsigned n = x % y; x = y; y = n; }
    return (uint64_t)(a / x) * b;
}

static uint32_t intern_samples(const ArtPixel *samples, ArtAxis x, ArtAxis y)
{
    SampleBlock q = {0};
    size_t i, count;
    uint32_t slot;
    q.samples = (ArtPixel *)samples;
    q.x = x; q.y = y;
    q.w = (uint32_t)art_axis_count(x); q.h = (uint32_t)art_axis_count(y);
    count = (size_t)q.w * q.h;
    q.hash = 0xCBF29CE484222325ull ^ x.step ^ ((uint64_t)y.step << 32) ^
             ((uint64_t)x.den << 17) ^ y.den ^ x.phase ^ ((uint64_t)y.phase << 24);
    for (i = 0; i < count; i++) q.hash = (q.hash ^ samples[i]) * 0x100000001B3ull;
    if (!quad_capacity && !grow_quads()) return 0;
    slot = quad_slot(&q, quad_table, quad_capacity * 2 - 1);
    if (quad_table[slot]) return quad_table[slot];
    if (!free_quad && quad_count == quad_capacity) {
        if (!grow_quads()) return 0;
        slot = quad_slot(&q, quad_table, quad_capacity * 2 - 1);
    }
    q.samples = (ArtPixel *)malloc(count * sizeof *q.samples);
    if (!q.samples) return 0;
    memcpy(q.samples, samples, count * sizeof *q.samples);
    uint32_t id = free_quad ? free_quad : ++quad_count;
    if (free_quad) free_quad = quads[id - 1].next_free;
    quads[id - 1] = q;
    live_quads++;
    collect_samples = 1;
    return quad_table[slot] = id;
}

ArtPixel art_sample_span(const ArtPixel *samples, ArtAxis x, ArtAxis y, int slot)
{
    uint32_t id;
    unsigned a = (unsigned)(samples[0] >> 56);
    size_t i, count = (size_t)art_axis_count(x) * (size_t)art_axis_count(y);
    for (i = 1; i < count && samples[i] == samples[0]; i++) {}
    if (i == count) return samples[0];
    id = intern_samples(samples, x, y);
    if (!id) {
        static int reported;
        if (!reported) { port_log("art: high-resolution sample cache exhausted"); reported = 1; }
        return samples[0];
    }
    for (i = 1; i < count; i++) if ((unsigned)(samples[i] >> 56) != a) { a = 128; break; }
    return (ArtPixel)a << 56 | (ArtPixel)id << 32 | QUAD_TAG | (unsigned)slot;
}

int art_has_hires(void) { return live_quads != 0; }

ArtPixel art_flip_y(ArtPixel pixel)
{
    return pixel & (BLEND_TAG | QUAD_TAG) ? pixel ^ FLIP_Y : pixel;
}

static uint32_t blend_id(ArtPixel pixel) { return pixel & BLEND_TAG ? (uint32_t)(pixel >> 32) : 0; }
static ArtPixel tagged(uint32_t id, ArtPixel index) { return (ArtPixel)id << 32 | BLEND_TAG | (index & 255); }

static void pixel_density(ArtPixel pixel, uint32_t *w, uint32_t *h)
{
    uint32_t id = blend_id(pixel);
    if (id) { *w = blends[id].sample_w; *h = blends[id].sample_h; }
    else if (pixel & QUAD_TAG) {
        const SampleBlock *q = &quads[quad_id(pixel) - 1];
        *w = q->w > 1 ? q->x.step : 1;
        *h = q->h > 1 ? q->y.step : 1;
    } else *w = *h = 1;
}

static uint32_t merge_density(uint32_t a, uint32_t b)
{
    uint64_t n;
    if (a == 1 || a == b) return b;
    if (b == 1) return a;
    n = common_axis(a, b);
    return n > INT_MAX ? INT_MAX : (uint32_t)n;
}

void art_frame_density(const ArtPixel *pixels, size_t count, int *w, int *h)
{
    size_t i;
    uint32_t width = (uint32_t)*w, height = (uint32_t)*h;
    for (i = 0; i < count; i++) if (pixels[i] & (QUAD_TAG | BLEND_TAG)) {
        uint32_t x, y;
        pixel_density(pixels[i], &x, &y);
        width = merge_density(width, x);
        height = merge_density(height, y);
    }
    *w = (int)width; *h = (int)height;
}

uint64_t art_pixel_hash(ArtPixel pixel)
{
    uint32_t id = blend_id(pixel);
    return id ? blends[id].hash ^ (pixel & FLIP_Y) : pixel;
}

static uint64_t mix(ArtPixel front, uint64_t back)
{
    uint64_t value = (front ^ back) * 0x9E3779B185EBCA87ull;
    return (value ^ (value >> 29)) * 0xC2B2AE3D27D4EB4Full;
}

static void link_blend(uint32_t id)
{
    Blend *b = &blends[id];
    uint32_t bucket = (uint32_t)b->hash & (capacity - 1);
    b->next = buckets[bucket];
    buckets[bucket] = id;
}

static int grow(void)
{
    uint32_t next = capacity ? capacity * 2 : 1024, id;
    Blend *data;
    uint32_t *table;
    if (next > BLEND_LIMIT) return 0;
    data = (Blend *)calloc(next, sizeof *data);
    table = (uint32_t *)calloc(next, sizeof *table);
    if (!data || !table) { free(data); free(table); return 0; }
    if (capacity) memcpy(data, blends, capacity * sizeof *data);
    free(blends); free(buckets);
    blends = data; buckets = table; capacity = next;
    for (id = 1; id <= used; id++) if (blends[id].used) link_blend(id);
    return 1;
}

static uint32_t intern(ArtPixel front, ArtPixel back)
{
    uint64_t hash = mix(front, art_pixel_hash(back));
    uint32_t id, under = blend_id(back);
    unsigned depth = under ? blends[under].depth + 1 : 1;
    if (depth > MAX_BLEND_DEPTH || (!capacity && !grow())) return 0;
    for (id = buckets[(uint32_t)hash & (capacity - 1)]; id; id = blends[id].next)
        if (blends[id].front == front && blends[id].back == back) return id;
    if (recycled) {
        id = recycled;
        recycled = blends[id].next;
    } else {
        if (used + 1 == capacity && !grow()) return 0;
        id = ++used;
    }
    {
        uint32_t fw, fh, bw, bh;
        pixel_density(front, &fw, &fh);
        pixel_density(back, &bw, &bh);
        blends[id] = (Blend){ .front = front, .back = back, .hash = hash,
            .sample_w = merge_density(fw, bw), .sample_h = merge_density(fh, bh),
            .depth = (uint16_t)depth, .used = 1 };
    }
    link_blend(id);
    new_blends++;
    return id;
}

static void mark_samples(ArtPixel pixel)
{
    if (pixel & QUAD_TAG) quads[quad_id(pixel) - 1].marked = 1;
}

void art_mark_blends(const ArtPixel *pixels, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        uint32_t id = blend_id(pixels[i]);
        mark_samples(pixels[i]);
        while (id && !blends[id].marked) {
            mark_samples(blends[id].front);
            mark_samples(blends[id].back);
            blends[id].marked = 1;
            id = blend_id(blends[id].back);
        }
    }
}

void art_release_samples(void)
{
    if (live_quads) collect_samples = 1;
}

void art_collect_blends(void)
{
    uint32_t id;
    if (new_blends < 8192 && !collect_samples) return;
    new_blends = 0;
    collect_samples = 0;
    art_mark_resources();
    art_mark_blends(art_vram, ART_VRAM_PIXELS);
    art_mark_blends(art_latch, 8);
    port_state_mark_blends();
    port_menu_mark_blends();
    if (quad_capacity) {
        memset(quad_table, 0, (size_t)quad_capacity * 2 * sizeof *quad_table);
        free_quad = live_quads = 0;
        for (id = quad_count; id; id--) {
            SampleBlock *q = &quads[id - 1];
            if (q->marked) {
                q->marked = 0;
                quad_table[quad_slot(q, quad_table, quad_capacity * 2 - 1)] = id;
                live_quads++;
            } else {
                free(q->samples);
                q->samples = NULL;
                q->next_free = free_quad;
                free_quad = id;
            }
        }
    }
    if (!live_quads) {
        free(quads); free(quad_table);
        quads = NULL; quad_table = NULL;
        free_quad = quad_count = quad_capacity = 0;
    }
    if (capacity) memset(buckets, 0, capacity * sizeof *buckets);
    recycled = 0;
    for (id = used; id; id--) {
        Blend *b = &blends[id];
        if (b->marked) { b->marked = 0; link_blend(id); }
        else { b->used = 0; b->next = recycled; recycled = id; }
    }
}

static unsigned axis_sample(ArtAxis axis, ArtPoint at, int flipped)
{
    uint64_t offset = (uint64_t)axis.phase * at.den;
    /* An exact boundary belongs to the texel on its right in the rendered image. */
    if (flipped) offset += (uint64_t)(at.den - at.num) * axis.step - 1;
    else offset += (uint64_t)at.num * axis.step;
    return (unsigned)(offset / ((uint64_t)axis.den * at.den));
}

static ArtPixel quad_sample(ArtPixel pixel, ArtPoint x, ArtPoint y)
{
    const SampleBlock *q = &quads[quad_id(pixel) - 1];
    unsigned sx = axis_sample(q->x, x, 0), sy = axis_sample(q->y, y, !!(pixel & FLIP_Y));
    ArtPixel texel = q->samples[(size_t)sy * q->w + sx];
    return (pixel >> 56) == 255 ? texel | (ArtPixel)255 << 56 : texel;
}

static uint32_t blend_weight(uint32_t remaining, unsigned alpha)
{
    return remaining < BLEND_CUTOFF ? 0 : (remaining * alpha + 127) / 255;
}

static uint32_t resolve_leaf(ArtPixel pixel, const uint32_t palette[16], ArtPoint x, ArtPoint y)
{
    unsigned slot = (unsigned)pixel & 255;
    uint32_t argb;
    if (pixel & QUAD_TAG) {
        ArtPixel texel = quad_sample(pixel, x, y);
        if (!(texel >> 56)) return 0;
        pixel = texel;
    }
    argb = (uint32_t)(pixel >> 32);
    if (!argb) return slot < 16 ? palette[slot] : 0;
    slot = ((unsigned)pixel >> 8) & 15;
    if (ega_palette[slot] == art_default_palette[slot]) return argb;
    return (argb & 0xFF000000u) | (palette[slot] & 0xFFFFFFu);
}

uint32_t art_resolve_at(ArtPixel pixel, const uint32_t palette[16], ArtPoint x, ArtPoint y)
{
    const uint32_t unit = BLEND_UNIT;
    uint32_t id = blend_id(pixel), remaining = unit, sum[3] = {0, 0, 0}, covered;
    int p, flipped = 0;
    if (!id) return resolve_leaf(pixel, palette, x, y);
    while (remaining >= BLEND_CUTOFF) {
        uint32_t rgba, weight;
        ArtPixel leaf = id ? blends[id].front : pixel;
        if (id) flipped ^= !!(pixel & FLIP_Y);
        rgba = resolve_leaf(flipped ? art_flip_y(leaf) : leaf, palette, x, y);
        weight = blend_weight(remaining, rgba >> 24);
        for (p = 0; p < 3; p++) sum[p] += weight * ((rgba >> (8 * p)) & 255);
        remaining -= weight;
        if (!id) break;
        pixel = blends[id].back;
        id = blend_id(pixel);
    }
    covered = unit - remaining;
    if (!covered) return 0;
    return ((covered * 255 + unit / 2) / unit) << 24 |
           ((sum[2] + covered / 2) / covered) << 16 |
           ((sum[1] + covered / 2) / covered) << 8 |
           (sum[0] + covered / 2) / covered;
}

uint32_t art_resolve_sample(ArtPixel pixel, const uint32_t palette[16], int x, int y, int w, int h)
{
    return art_resolve_at(pixel, palette, (ArtPoint){ 2u * x + 1, 2u * w }, (ArtPoint){ 2u * y + 1, 2u * h });
}

uint32_t art_resolve(ArtPixel pixel, const uint32_t palette[16])
{
    return art_resolve_sample(pixel, palette, 0, 0, 1, 1);
}

void art_resolve_block(ArtPixel pixel, const uint32_t palette[16], uint32_t *out, int stride, int w, int h)
{
    int x, y;
    if (!(pixel & (QUAD_TAG | BLEND_TAG))) {
        uint32_t color = resolve_leaf(pixel, palette, (ArtPoint){1, 2}, (ArtPoint){1, 2});
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) out[(size_t)y * stride + x] = color;
        return;
    }
    for (y = 0; y < h; y++) for (x = 0; x < w; x++)
        out[(size_t)y * stride + x] = art_resolve_sample(pixel, palette, x, y, w, h);
}

/* Use each source boundary once. A common integer grid would explode for
 * otherwise modest mixtures such as 3x, 4x and 7x. */
#define TRIM_POINTS 4097
#define TRIM_CELLS 4096
typedef struct {
    ArtPoint edges[TRIM_POINTS];
    unsigned char seen[TRIM_POINTS];
    int count;
} TrimAxis;

static int add_edges(TrimAxis *axis, ArtAxis span, int flipped)
{
    unsigned i, size = (unsigned)art_axis_count(span);
    if (size >= TRIM_POINTS) return 0;
    if (span.den == 1 && !span.phase) {
        if (axis->seen[size]) return 1;
        axis->seen[size] = 1;
    }
    for (i = 1; i < size; i++) {
        uint64_t n = (uint64_t)i * span.den - span.phase;
        int lo = 0, hi = axis->count - 1;
        if (flipped) n = span.step - n;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            ArtPoint p = axis->edges[mid];
            if ((uint64_t)p.num * span.step < n * p.den) lo = mid + 1;
            else hi = mid;
        }
        if ((uint64_t)axis->edges[lo].num * span.step == n * axis->edges[lo].den) continue;
        if (axis->count == TRIM_POINTS) return 0;
        memmove(&axis->edges[lo + 1], &axis->edges[lo], (size_t)(axis->count - lo) * sizeof axis->edges[0]);
        axis->edges[lo] = (ArtPoint){ (uint32_t)n, span.step };
        axis->count++;
    }
    return 1;
}

static int trim_grid(ArtPixel pixel, TrimAxis *x, TrimAxis *y)
{
    uint32_t id;
    int flipped = 0;
    x->count = y->count = 2;
    x->edges[0] = y->edges[0] = (ArtPoint){0, 1};
    x->edges[1] = y->edges[1] = (ArtPoint){1, 1};
    while ((id = blend_id(pixel)) != 0) {
        ArtPixel front = blends[id].front;
        flipped ^= !!(pixel & FLIP_Y);
        if (front & QUAD_TAG) {
            const SampleBlock *q = &quads[quad_id(front) - 1];
            if (!add_edges(x, q->x, 0) || !add_edges(y, q->y, flipped ^ !!(front & FLIP_Y)) ||
                (x->count - 1) * (y->count - 1) > TRIM_CELLS) return 0;
        }
        pixel = blends[id].back;
    }
    return 1;
}

/* Drop a layer only if none of its samples contributes to the result. */
static ArtPixel trim_blend(ArtPixel pixel)
{
    ArtPixel layers[MAX_BLEND_DEPTH], base;
    uint32_t remaining[TRIM_CELLS];
    TrimAxis x = {0}, y = {0};
    unsigned count = 0;
    int flipped = 0, w, h, sample;
    if (!trim_grid(pixel, &x, &y)) return 0;
    w = x.count - 1; h = y.count - 1;
    for (sample = 0; sample < w * h; sample++) remaining[sample] = BLEND_UNIT;
    while (blend_id(pixel)) {
        const Blend *b = &blends[blend_id(pixel)];
        ArtPixel front;
        int visible = 0;
        flipped ^= !!(pixel & FLIP_Y);
        front = flipped ? art_flip_y(b->front) : b->front;
        for (sample = 0; sample < w * h; sample++) {
            unsigned alpha = (unsigned)(front >> 56);
            uint32_t weight;
            if (remaining[sample] < BLEND_CUTOFF) continue;
            if ((front & QUAD_TAG) && alpha != 255) {
                alpha = (unsigned)(quad_sample(front, x.edges[sample % w], y.edges[sample / w]) >> 56);
            }
            weight = blend_weight(remaining[sample], alpha);
            remaining[sample] -= weight;
            visible |= weight != 0;
        }
        if (visible) layers[count++] = front;
        pixel = b->back;
    }
    base = flipped ? art_flip_y(pixel) : pixel;
    if (count == MAX_BLEND_DEPTH) return 0;
    while (count) {
        ArtPixel front = layers[--count];
        uint32_t id = intern(front, base);
        if (!id) return 0;
        base = tagged(id, (base & 255) >= 16 ? base : front);
    }
    return base;
}

ArtPixel art_over(ArtPixel src, ArtPixel dst, int opaque)
{
    unsigned alpha = (unsigned)(src >> 56);
    uint32_t id;
    if (opaque || alpha == 255) return src | ((ArtPixel)255 << 56);
    if (!alpha) return dst;
    if (dst == 16 || dst == 17) return (src & ~(ArtPixel)255) | dst;
    id = blend_id(dst);
    if (id && blends[id].depth == MAX_BLEND_DEPTH) {
        ArtPixel shorter = trim_blend(dst);
        if (!shorter) return dst;
        dst = shorter;
    }
    id = intern(src, dst);
    return id ? tagged(id, (dst & 255) >= 16 ? dst : src) : (alpha >= 128 ? src | ((ArtPixel)255 << 56) : dst);
}

/* Assign file-local IDs in dependency order, so no runtime handles go on disk. */
static void order_roots(const ArtPixel *pixels, size_t count, uint32_t *ids, uint32_t *order, uint32_t *total)
{
    size_t i;
    for (i = 0; i < count; i++) {
        uint32_t id = blend_id(pixels[i]), first = *total, last, n;
        while (id && !ids[id]) {
            order[(*total)++] = id;
            id = blend_id(blends[id].back);
        }
        for (n = first, last = *total; n < first + (*total - first) / 2; n++) {
            uint32_t swap = order[n];
            order[n] = order[--last]; order[last] = swap;
        }
        for (n = first; n < *total; n++) ids[order[n]] = n + 1;
    }
}

static ArtPixel file_pixel(ArtPixel pixel, const uint32_t *ids, const uint32_t *quad_ids)
{
    uint32_t id = blend_id(pixel);
    if (id) return tagged(ids[id], pixel) | (pixel & FLIP_Y);
    if (pixel & QUAD_TAG) return (pixel & 0xff000000ffffffffull) | (ArtPixel)quad_ids[quad_id(pixel)] << 32;
    return pixel;
}

static void mark_quad(ArtPixel pixel, uint32_t *quad_ids, uint32_t *n)
{
    if ((pixel & QUAD_TAG) && !quad_ids[quad_id(pixel)]) {
        quad_ids[quad_id(pixel)] = 1;
        ++*n;
    }
}

static int write_quads(FILE *file, const uint32_t *order, uint32_t blends_used, uint32_t *quad_ids)
{
    uint32_t i, count = 0, next = 0;
    for (i = 0; i < ART_DISPLAY_PIXELS; i++) mark_quad(art_vram[i], quad_ids, &count);
    for (i = 0; i < 8; i++) mark_quad(art_latch[i], quad_ids, &count);
    for (i = 0; i < blends_used; i++) {
        const Blend *b = &blends[order[i]];
        mark_quad(b->front, quad_ids, &count);
        mark_quad(b->back, quad_ids, &count);
    }
    if (fwrite(&count, sizeof count, 1, file) != 1) return 0;
    for (i = 1; i <= quad_count; i++) if (quad_ids[i]) {
        const SampleBlock *q = &quads[i - 1];
        uint32_t shape[6] = { q->x.step, q->x.den, q->x.phase, q->y.step, q->y.den, q->y.phase };
        size_t n = (size_t)q->w * q->h;
        if (fwrite(shape, sizeof shape, 1, file) != 1 || fwrite(q->samples, sizeof *q->samples, n, file) != n) return 0;
        quad_ids[i] = ++next;
    }
    return 1;
}

int art_write_display(FILE *file, int hires)
{
    uint32_t count = 0, n, *ids = NULL, *order = NULL, *quad_ids = NULL;
    size_t i;
    ArtPixel *page = (ArtPixel *)malloc((ART_DISPLAY_PIXELS + 8) * sizeof *page);
    int ok = 0;
    if (!page) return 0;
    if (used) {
        ids = (uint32_t *)calloc((size_t)used + 1, sizeof *ids);
        order = (uint32_t *)malloc((size_t)used * sizeof *order);
        if (!ids || !order) goto done;
        order_roots(art_vram, ART_DISPLAY_PIXELS, ids, order, &count);
        order_roots(art_latch, 8, ids, order, &count);
    }
    if (hires) {
        quad_ids = (uint32_t *)calloc((size_t)quad_count + 1, sizeof *quad_ids);
        if (!quad_ids || !write_quads(file, order, count, quad_ids)) goto done;
    }
    if (fwrite(&count, sizeof count, 1, file) != 1) goto done;
    for (n = 0; n < count; n++) {
        const Blend *b = &blends[order[n]];
        ArtPixel pair[2] = { file_pixel(b->front, ids, quad_ids), file_pixel(b->back, ids, quad_ids) };
        if (fwrite(pair, sizeof pair, 1, file) != 1) goto done;
    }
    for (i = 0; i < ART_DISPLAY_PIXELS; i++) page[i] = file_pixel(art_vram[i], ids, quad_ids);
    for (i = 0; i < 8; i++) page[ART_DISPLAY_PIXELS + i] = file_pixel(art_latch[i], ids, quad_ids);
    ok = fwrite(page, sizeof *page, ART_DISPLAY_PIXELS + 8, file) == ART_DISPLAY_PIXELS + 8;
done:
    free(page); free(ids); free(order); free(quad_ids);
    return ok;
}

static int map_quad(ArtPixel *pixel, const uint32_t *ids, uint32_t count)
{
    uint32_t id;
    if (!(*pixel & QUAD_TAG)) return 1;
    id = quad_id(*pixel);
    if ((*pixel & BLEND_TAG) || !id || id > count) return 0;
    *pixel = (*pixel & 0xff000000ffffffffull) | (ArtPixel)ids[id - 1] << 32;
    return 1;
}

ArtPixel *art_read_display(FILE *file, ArtPixel latch[8], int format)
{
    uint32_t count, i, *ids = NULL, *quad_ids = NULL, saved_quads = 0;
    ArtPixel *page = NULL;
    if (format >= 3) {
        long first = ftell(file), end;
        if (first < 0 || fseek(file, 0, SEEK_END) != 0 || (end = ftell(file)) < first ||
            fseek(file, first, SEEK_SET) != 0) goto invalid;
        if (fread(&saved_quads, sizeof saved_quads, 1, file) != 1 || saved_quads > QUAD_LIMIT) goto invalid;
        if (saved_quads) {
            quad_ids = (uint32_t *)malloc((size_t)saved_quads * sizeof *quad_ids);
            if (!quad_ids) goto invalid;
        }
        for (i = 0; i < saved_quads; i++) {
            ArtPixel *samples;
            ArtAxis x = {2, 1, 0}, y = {2, 1, 0};  /* RGB3 stored fixed 2×2 blocks. */
            uint64_t n;
            size_t sample;
            long at;
            if (format >= 5) {
                uint32_t shape[6];
                if (fread(shape, sizeof shape, 1, file) != 1) goto invalid;
                x = (ArtAxis){shape[0], shape[1], shape[2]};
                y = (ArtAxis){shape[3], shape[4], shape[5]};
            } else if (format == 4) {
                uint32_t shape[2];
                if (fread(shape, sizeof shape, 1, file) != 1) goto invalid;
                x.step = shape[0]; y.step = shape[1];
            }
            if (!x.step || !x.den || x.phase >= x.den || !y.step || !y.den || y.phase >= y.den ||
                x.step > INT_MAX || x.den > INT_MAX || y.step > INT_MAX || y.den > INT_MAX ||
                art_axis_count(x) > INT_MAX || art_axis_count(y) > INT_MAX) goto invalid;
            n = art_axis_count(x) * art_axis_count(y);
            at = ftell(file);
            if (at < 0 || at > end ||
                n > (uint64_t)(end - at) / sizeof *samples || n > SIZE_MAX / sizeof *samples) goto invalid;
            samples = (ArtPixel *)malloc((size_t)n * sizeof *samples);
            if (!samples) goto invalid;
            if (fread(samples, sizeof *samples, (size_t)n, file) != n) { free(samples); goto invalid; }
            for (sample = 0; sample < n; sample++)
                if (samples[sample] & (BLEND_TAG | QUAD_TAG)) break;
            if (sample == n) quad_ids[i] = intern_samples(samples, x, y);
            else quad_ids[i] = 0;
            free(samples);
            if (!quad_ids[i]) goto invalid;
        }
    }
    if (fread(&count, sizeof count, 1, file) != 1 || count >= BLEND_LIMIT) goto invalid;
    if (count) {
        ids = (uint32_t *)calloc((size_t)count + 1, sizeof *ids);
        if (!ids) goto invalid;
    }
    for (i = 1; i <= count; i++) {
        ArtPixel pair[2];
        uint32_t back;
        unsigned alpha;
        if (fread(pair, sizeof pair, 1, file) != 1 ||
            !map_quad(&pair[0], quad_ids, saved_quads) || !map_quad(&pair[1], quad_ids, saved_quads)) goto invalid;
        alpha = (unsigned)(pair[0] >> 56);
        back = blend_id(pair[1]);
        if (alpha == 0 || alpha == 255 || (pair[0] & BLEND_TAG) ||
            (pair[1] & BLEND_TAG && (!back || back >= i))) goto invalid;
        if (back) pair[1] = tagged(ids[back], pair[1]) | (pair[1] & FLIP_Y);
        ids[i] = intern(pair[0], pair[1]);
        if (!ids[i]) goto invalid;
    }
    page = (ArtPixel *)malloc(ART_DISPLAY_PIXELS * sizeof *page);
    if (!page || fread(page, sizeof *page, ART_DISPLAY_PIXELS, file) != ART_DISPLAY_PIXELS ||
        fread(latch, sizeof *latch, 8, file) != 8) goto invalid;
    for (i = 0; i < ART_DISPLAY_PIXELS + 8; i++) {
        ArtPixel *pixel = i < ART_DISPLAY_PIXELS ? page + i : latch + (i - ART_DISPLAY_PIXELS);
        uint32_t id = blend_id(*pixel);
        if (!map_quad(pixel, quad_ids, saved_quads)) goto invalid;
        if (*pixel & BLEND_TAG) {
            if (!id || id > count) goto invalid;
            *pixel = tagged(ids[id], *pixel) | (*pixel & FLIP_Y);
        }
    }
    free(ids); free(quad_ids);
    return page;
invalid:
    free(page); free(ids); free(quad_ids);
    return NULL;
}

/* RGB1 stored the whole color VRAM. Only the old display pages belong to
 * the save; leave the live game's tile and backdrop cache alone. */
ArtPixel *art_read_legacy_display(FILE *file, ArtPixel latch[8])
{
    ArtPixel *page = (ArtPixel *)malloc(ART_DISPLAY_PIXELS * sizeof *page);
    size_t i;
    if (!page || fread(page, sizeof *page, ART_DISPLAY_PIXELS, file) != ART_DISPLAY_PIXELS ||
        fseek(file, (long)((ART_VRAM_PIXELS - ART_DISPLAY_PIXELS) * sizeof *page), SEEK_CUR) != 0 ||
        fread(latch, sizeof *latch, 8, file) != 8) goto invalid;
    for (i = 0; i < ART_DISPLAY_PIXELS; i++) if (page[i] & (BLEND_TAG | QUAD_TAG)) goto invalid;
    for (i = 0; i < 8; i++) if (latch[i] & (BLEND_TAG | QUAD_TAG)) goto invalid;
    return page;
invalid:
    free(page);
    return NULL;
}
