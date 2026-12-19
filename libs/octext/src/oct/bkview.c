/* A data table's view and a chart's geometry: see bkview.h. */
#include "oct/bkview.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ---- a data table ----------------------------------------------------------- */

int oct_bk_table_numeric(const oct_bk_block *b, size_t col) {
    if (!b || !b->has_num || col >= b->cols || b->rows < 2) return 0;
    for (size_t r = 1; r < b->rows; r++)
        if (!b->has_num[r * b->cols + col]) return 0;
    return 1;
}

/* Whether `hay` holds `needle`, ignoring case (ASCII). */
static int holds(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!hay) return 0;
    for (const char *p = hay; *p; p++) {
        size_t k = 0;
        while (k < n && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

static int words_cmp(const char *a, const char *b) {
    a = a ? a : ""; b = b ? b : "";
    for (;; a++, b++) {
        int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b);
        if (x != y || !x) return x - y;
    }
}

/* The sort, stable: an insertion sort over at most 200 rows. */
static int row_cmp(const oct_bk_block *b, size_t col, int numeric, size_t x, size_t y) {
    if (numeric) {
        double u = b->nums[x * b->cols + col], v = b->nums[y * b->cols + col];
        return u < v ? -1 : u > v ? 1 : 0;
    }
    return words_cmp(b->cells[x][col], b->cells[y][col]);
}

size_t oct_bk_table_view(const oct_bk_block *b, const char *filter, int sort_col, int desc, size_t page,
                         size_t *out, size_t cap, size_t *n_match, size_t *n_pages) {
    if (n_match) *n_match = 0;
    if (n_pages) *n_pages = 0;
    if (!b || b->rows < 2 || !b->cols) return 0;
    size_t *idx = malloc(b->rows * sizeof *idx), n = 0;
    if (!idx) return 0;
    for (size_t r = 1; r < b->rows; r++) {
        int keep = !filter || !filter[0];
        for (size_t c = 0; !keep && c < b->cols; c++) keep = holds(b->cells[r][c], filter);
        if (keep) idx[n++] = r;
    }
    if (sort_col >= 0 && (size_t)sort_col < b->cols) {
        size_t col = (size_t)sort_col;
        int numeric = oct_bk_table_numeric(b, col);
        for (size_t i = 1; i < n; i++) {
            size_t v = idx[i], j = i;
            while (j > 0) {
                int c = row_cmp(b, col, numeric, idx[j - 1], v);
                if (desc ? c >= 0 : c <= 0) break;
                idx[j] = idx[j - 1];
                j--;
            }
            idx[j] = v;
        }
    }
    size_t ps = b->page_size ? b->page_size : 5;
    if (n_match) *n_match = n;
    if (n_pages) *n_pages = (n + ps - 1) / ps;
    size_t got = 0;
    for (size_t i = page * ps; i < n && i < (page + 1) * ps && got < cap; i++) out[got++] = idx[i];
    free(idx);
    return got;
}

/* ---- a chart ------------------------------------------------------------------ */

void oct_bk_chart_range(const oct_bk_chart *c, double *lo, double *hi) {
    double a = 0, z = 0;
    for (size_t s = 0; c && s < c->n_series; s++)
        for (size_t k = 0; k < c->n_cats; k++) {
            double v = c->series[s].v[k];
            if (v < a) a = v;
            if (v > z) z = v;
        }
    if (a == z) z = a + 1;
    *lo = a; *hi = z;
}

static float y_of(double v, double lo, double hi, oct_bk_box box) {
    return box.y + (float)((hi - v) / (hi - lo)) * box.h;
}

float oct_bk_chart_zero(const oct_bk_chart *c, oct_bk_box box) {
    double lo, hi;
    oct_bk_chart_range(c, &lo, &hi);
    return y_of(0, lo, hi, box);
}

int oct_bk_chart_bar(const oct_bk_chart *c, size_t s, size_t k, oct_bk_box box, oct_bk_box *out) {
    if (!c || c->kind != OCT_BK_CHART_BAR || s >= c->n_series || k >= c->n_cats) return -1;
    double lo, hi;
    oct_bk_chart_range(c, &lo, &hi);
    float share = box.w / (float)c->n_cats, inner = share * 0.8f, bw = inner / (float)c->n_series;
    float zero = y_of(0, lo, hi, box), top = y_of(c->series[s].v[k], lo, hi, box);
    out->x = box.x + share * (float)k + (share - inner) / 2 + bw * (float)s;
    out->w = bw;
    out->y = top < zero ? top : zero;
    out->h = top < zero ? zero - top : top - zero;
    return 0;
}

int oct_bk_chart_point(const oct_bk_chart *c, size_t s, size_t k, oct_bk_box box, float *x, float *y) {
    if (!c || (c->kind != OCT_BK_CHART_LINE && c->kind != OCT_BK_CHART_AREA) || s >= c->n_series || k >= c->n_cats) return -1;
    double lo, hi;
    oct_bk_chart_range(c, &lo, &hi);
    float share = box.w / (float)c->n_cats;
    *x = box.x + share * (float)k + share / 2;
    *y = y_of(c->series[s].v[k], lo, hi, box);
    return 0;
}

size_t oct_bk_pie_slices(const oct_bk_chart *c, double *start, double *sweep, size_t cap) {
    if (!c || c->kind != OCT_BK_CHART_PIE || !c->n_series) return 0;
    double sum = 0;
    for (size_t k = 0; k < c->n_cats; k++) if (c->series[0].v[k] > 0) sum += c->series[0].v[k];
    if (sum <= 0) return 0;
    double at = 0;
    size_t n = 0;
    for (size_t k = 0; k < c->n_cats && n < cap; k++) {
        double v = c->series[0].v[k] > 0 ? c->series[0].v[k] / sum : 0;
        start[n] = at; sweep[n] = v;
        at += v;
        n++;
    }
    return n;
}
