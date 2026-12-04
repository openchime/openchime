/*
 * tools/gen/icons.c -- the icon baker.
 *
 * Flattens the vendored Lucide SVGs (external/lucide/icons) and OpenChime's
 * own, drawn in Lucide's conventions (libs/ocplat/data/icons), into
 * platform-agnostic path data: libs/ocplat/src/ocp/icons.h and icons.c.
 *
 * Lucide icons are ISC-licensed line icons on a 24x24 viewBox, stroked (width
 * 2, round caps and joins). Every element (path, circle, ellipse, rect, line,
 * polyline, polygon) becomes Move, Line, Cubic and Close verbs in that 24x24
 * space; each client strokes them with its native vector API. An arc becomes
 * cubics of a twelfth of a turn each at most. A transform is not read: no
 * icon has one, and an icon that does is refused.
 *
 * Run by hand, from the tree's root, when an icon is added or changed:
 *
 *     make build/tools/icons && build/tools/icons
 *
 * Not part of what ships; only the generated icons.c is.
 */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAU 6.283185307179586476925286766559

/* The enum's suffix and the SVG's name, in the enum's order. */
static const struct { const char *name, *file; } ICONS[] = {
    { "HOME", "house" },
    { "DMS", "message-square" },
    { "ACTIVITY", "activity" },
    { "FILE", "file" },
    { "BOOKMARK", "bookmark" },
    { "ELLIPSIS", "ellipsis" },
    { "SETTINGS", "settings" },
    { "PLUS", "plus" },
    { "BELL", "bell" },
    { "USER", "circle-user" },
    { "SQUARE_PEN", "square-pen" },
    { "SEARCH", "search" },
    { "SEND", "send" },
    { "SMILE", "smile" },
    { "AT", "at_sign" },
    { "DOWNLOAD", "download" },
    { "PIN", "pin" },
    { "CROWN", "crown" },
    { "SHIELD", "shield" },
    { "VIDEO", "video" },
    { "PLAY", "play" },
    { "PAUSE", "pause" },
    { "VOLUME", "volume-2" },
    { "MUTE", "volume-x" },
    { "MIC", "mic" },
    { "FREETALK", "audio-lines" },
    { "PHONE", "phone" },
    { "PHONE_OFF", "phone-off" },
    { "MIC_OFF", "mic-off" },
    { "USER_PLUS", "user-plus" },
    { "SCREEN_SHARE", "screen-share" },
    { "SCREEN_SHARE_OFF", "screen-share-off" },
    { "MAXIMIZE", "maximize" },
    { "MINIMIZE", "minimize" },
    { "ALERT", "triangle-alert" },
    { "SHIELD_ALERT", "shield-alert" },
    { "CHECK", "circle-check" },
    { "INFO", "info" },
    { "CLOSE", "x" },
    { "UNDO", "undo-2" },
    { "SPARKLES", "sparkles" },
    { "MESSAGE", "message-circle" },
    { "CALENDAR", "calendar" },
    { "CHEVRON_DOWN", "chevron-down" },
    { "CHEVRON_UP", "chevron-up" },
    { "PERSON_ADD", "person_add" },
    { "GROUP_ADD", "group_add" },
};
#define ICON_COUNT ((int)(sizeof ICONS / sizeof ICONS[0]))

/* Lucide's, and the ones we drew ourselves: in Lucide's conventions but not
 * Lucide's work, so they live outside external/ and the ISC attribution there
 * stays accurate. */
#define LUCIDE_DIR "external/lucide/icons"
#define LOCAL_DIR  "libs/ocplat/data/icons"
#define OUT_H      "libs/ocplat/src/ocp/icons.h"
#define OUT_C      "libs/ocplat/src/ocp/icons.c"

typedef struct { char op; double v[6]; } seg;
typedef struct { seg *s; int n, cap; } segs;

static const char *g_file = "";   /* the SVG being read, for an error's sake */

static _Noreturn void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "icons: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void push(segs *o, char op, double a, double b, double c, double d, double e, double f) {
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 64;
        o->s = realloc(o->s, (size_t)o->cap * sizeof *o->s);
        if (!o->s) die("out of memory");
    }
    seg *s = &o->s[o->n++];
    s->op = op;
    s->v[0] = a; s->v[1] = b; s->v[2] = c; s->v[3] = d; s->v[4] = e; s->v[5] = f;
}

/* An elliptical arc as cubics, a twelfth of a turn each at most: from (x0, y0),
 * the point at start_t on the ellipse centred (cx, cy) with radii rx and ry
 * turned by theta, through sweep radians, to (x1, y1). */
static void arc_pieces(segs *o, double x0, double y0, double x1, double y1, double cx, double cy,
                       double rx, double ry, double theta, double start_t, double sweep) {
    /* A hair under the count, so a quarter turn is three pieces and not four
     * for the last bit of the division. */
    int n = (int)ceil(fabs(sweep) / (TAU / 12.0) - 1e-9);
    if (n <= 0) return;
    double slice = sweep / n, ct = cos(theta), st = sin(theta), t = start_t, px = x0, py = y0;
    double alpha = sin(slice) * (sqrt(4.0 + 3.0 * pow(tan(slice / 2.0), 2.0)) - 1.0) / 3.0;
    for (int i = 0; i < n; i++) {
        double t2 = t + slice;
        double d1x = -rx * ct * sin(t) - ry * st * cos(t), d1y = -rx * st * sin(t) + ry * ct * cos(t);
        double ex = cx + rx * cos(t2) * ct - ry * sin(t2) * st;
        double ey = cy + rx * cos(t2) * st + ry * sin(t2) * ct;
        if (i == n - 1) { ex = x1; ey = y1; }
        double d2x = -rx * ct * sin(t2) - ry * st * cos(t2), d2y = -rx * st * sin(t2) + ry * ct * cos(t2);
        push(o, 'C', px + alpha * d1x, py + alpha * d1y, ex - alpha * d2x, ey - alpha * d2y, ex, ey);
        px = ex; py = ey; t = t2;
    }
}

/* A path's arc, given as SVG gives it: from (x0, y0) to (x1, y1) on an ellipse
 * of radii rx and ry turned by rot degrees, the large one or the small, swept
 * clockwise or not. An arc to where it starts, or of no radius, is nothing. */
static void arc_to(segs *o, double x0, double y0, double rx, double ry, double rot, int large, int sweep,
                   double x1, double y1) {
    if ((x0 == x1 && y0 == y1) || rx == 0 || ry == 0) return;
    rx = fabs(rx); ry = fabs(ry);
    double phi = rot * TAU / 360.0, cosr = cos(phi), sinr = sin(phi);
    double dx = (x0 - x1) / 2, dy = (y0 - y1) / 2;
    double xp = cosr * dx + sinr * dy, yp = -sinr * dx + cosr * dy;
    double check = xp * xp / (rx * rx) + yp * yp / (ry * ry);
    if (check > 1) { rx *= sqrt(check); ry *= sqrt(check); }      /* radii too small to reach */
    double t1 = rx * rx * yp * yp, t2 = ry * ry * xp * xp;
    double c = sqrt(fabs((rx * rx * ry * ry - t1 - t2) / (t1 + t2)));
    if (large == sweep) c = -c;
    double cxp = c * rx * yp / ry, cyp = -c * ry * xp / rx;
    double cx = cosr * cxp - sinr * cyp + (x0 + x1) / 2, cy = sinr * cxp + cosr * cyp + (y0 + y1) / 2;
    double ux = (xp - cxp) / rx, uy = (yp - cyp) / ry, vx = (-xp - cxp) / rx, vy = (-yp - cyp) / ry;
    double d = (ux * vx + uy * vy) / sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy));
    if (d > 1) d = 1; else if (d < -1) d = -1;
    double delta = acos(d) * 360.0 / TAU;
    if (ux * vy - uy * vx < 0) delta = -delta;
    delta = fmod(delta, 360.0);
    if (delta < 0) delta += 360.0;
    if (!sweep) delta -= 360.0;
    arc_pieces(o, x0, y0, x1, y1, cx, cy, rx, ry, phi, atan2(uy, ux), delta * TAU / 360.0);
}

/* --- A path's data ------------------------------------------------------------ */

typedef struct { const char *p; } cursor;

static void skip(cursor *c) {
    while (*c->p == ',' || isspace((unsigned char)*c->p)) c->p++;
}
static int more(cursor *c) {      /* whether a number is next */
    skip(c);
    return *c->p == '-' || *c->p == '+' || *c->p == '.' || isdigit((unsigned char)*c->p);
}
static double num(cursor *c) {
    if (!more(c)) die("%s: a path lacks a number at \"%.20s\"", g_file, c->p);
    char *end;
    double v = strtod(c->p, &end);
    if (end == c->p) die("%s: a path lacks a number at \"%.20s\"", g_file, c->p);
    c->p = end;
    return v;
}
static int flag(cursor *c) {      /* an arc's flag: one digit, with or without a separator after it */
    skip(c);
    if (*c->p != '0' && *c->p != '1') die("%s: an arc's flag is not 0 or 1 at \"%.20s\"", g_file, c->p);
    return *c->p++ - '0';
}

static void path(segs *o, const char *d) {
    cursor c = { d };
    double x = 0, y = 0, sx = 0, sy = 0;     /* the current point, and where its subpath started */
    double kx = 0, ky = 0;                   /* the last control point, which S and T reflect */
    char prev = 0;                           /* the verb before this one, in capitals */
    for (;;) {
        skip(&c);
        if (!*c.p) break;
        if (!isalpha((unsigned char)*c.p)) die("%s: a path lacks a command at \"%.20s\"", g_file, c.p);
        char cmd = *c.p++;
        int rel = islower((unsigned char)cmd) != 0;
        char up = (char)toupper((unsigned char)cmd);
        if (up == 'Z') {
            push(o, 'Z', 0, 0, 0, 0, 0, 0);
            x = sx; y = sy;
            prev = 'Z';
            continue;
        }
        do {
            double bx = rel ? x : 0, by = rel ? y : 0;
            char did = up;
            switch (up) {
            case 'M':
                x = bx + num(&c); y = by + num(&c);
                push(o, 'M', x, y, 0, 0, 0, 0);
                sx = x; sy = y;
                up = 'L';                    /* more pairs after a move are lines */
                break;
            case 'L':
                x = bx + num(&c); y = by + num(&c);
                push(o, 'L', x, y, 0, 0, 0, 0);
                break;
            case 'H':
                x = bx + num(&c);
                push(o, 'L', x, y, 0, 0, 0, 0);
                break;
            case 'V':
                y = by + num(&c);
                push(o, 'L', x, y, 0, 0, 0, 0);
                break;
            case 'C': {
                double x1 = bx + num(&c), y1 = by + num(&c), x2 = bx + num(&c), y2 = by + num(&c);
                x = bx + num(&c); y = by + num(&c);
                push(o, 'C', x1, y1, x2, y2, x, y);
                kx = x2; ky = y2;
                break;
            }
            case 'S': {
                double x1 = x, y1 = y;
                if (prev == 'C' || prev == 'S') { x1 = 2 * x - kx; y1 = 2 * y - ky; }
                double x2 = bx + num(&c), y2 = by + num(&c);
                x = bx + num(&c); y = by + num(&c);
                push(o, 'C', x1, y1, x2, y2, x, y);
                kx = x2; ky = y2;
                break;
            }
            case 'Q':
            case 'T': {
                double qx = x, qy = y, x0 = x, y0 = y;
                if (up == 'Q') { qx = bx + num(&c); qy = by + num(&c); }
                else if (prev == 'Q' || prev == 'T') { qx = 2 * x - kx; qy = 2 * y - ky; }
                x = bx + num(&c); y = by + num(&c);
                push(o, 'C', x0 + 2.0 / 3.0 * (qx - x0), y0 + 2.0 / 3.0 * (qy - y0),
                     x + 2.0 / 3.0 * (qx - x), y + 2.0 / 3.0 * (qy - y), x, y);
                kx = qx; ky = qy;
                break;
            }
            case 'A': {
                double rx = num(&c), ry = num(&c), rot = num(&c);
                int large = flag(&c), sweep = flag(&c);
                double ex = bx + num(&c), ey = by + num(&c);
                arc_to(o, x, y, rx, ry, rot, large, sweep, ex, ey);
                x = ex; y = ey;
                break;
            }
            default:
                die("%s: a path has the command %c, which is not read", g_file, cmd);
            }
            prev = did;
        } while (more(&c));
    }
}

/* --- The shapes ----------------------------------------------------------------- */

static void ellipse(segs *o, double cx, double cy, double rx, double ry) {
    if (rx == 0 || ry == 0) return;
    double px = cx + rx, py = cy;
    push(o, 'M', px, py, 0, 0, 0, 0);
    for (int i = 0; i < 4; i++) {            /* four quarter turns, clockwise */
        double t0 = i * TAU / 4, t1 = (i + 1) * TAU / 4;
        double ex = cx + rx * cos(t1), ey = cy + ry * sin(t1);
        arc_pieces(o, px, py, ex, ey, cx, cy, rx, ry, 0.0, t0, TAU / 4);
        px = ex; py = ey;
    }
    push(o, 'Z', 0, 0, 0, 0, 0, 0);
}

static void rect(segs *o, double x, double y, double w, double h, double rx, double ry) {
    if (w == 0 || h == 0) return;
    rx = fabs(rx); ry = fabs(ry);
    if (rx > w / 2) rx = w / 2;
    if (ry > h / 2) ry = h / 2;
    if (rx == 0 && ry == 0) {
        push(o, 'M', x, y, 0, 0, 0, 0);
        push(o, 'L', x + w, y, 0, 0, 0, 0);
        push(o, 'L', x + w, y + h, 0, 0, 0, 0);
        push(o, 'L', x, y + h, 0, 0, 0, 0);
        push(o, 'Z', 0, 0, 0, 0, 0, 0);
        return;
    }
    push(o, 'M', x + rx, y, 0, 0, 0, 0);
    push(o, 'L', x + w - rx, y, 0, 0, 0, 0);
    arc_to(o, x + w - rx, y, rx, ry, 0, 0, 1, x + w, y + ry);
    push(o, 'L', x + w, y + h - ry, 0, 0, 0, 0);
    arc_to(o, x + w, y + h - ry, rx, ry, 0, 0, 1, x + w - rx, y + h);
    push(o, 'L', x + rx, y + h, 0, 0, 0, 0);
    arc_to(o, x + rx, y + h, rx, ry, 0, 0, 1, x, y + h - ry);
    push(o, 'L', x, y + ry, 0, 0, 0, 0);
    arc_to(o, x, y + ry, rx, ry, 0, 0, 1, x + rx, y);
    push(o, 'Z', 0, 0, 0, 0, 0, 0);
}

static void poly(segs *o, const char *points, int closed) {
    cursor c = { points };
    int n = 0;
    while (more(&c)) {
        double x = num(&c), y = num(&c);
        push(o, n++ ? 'L' : 'M', x, y, 0, 0, 0, 0);
    }
    if (closed && n) push(o, 'Z', 0, 0, 0, 0, 0, 0);
}

/* --- An SVG ------------------------------------------------------------------------ */

/* The value of an attribute in an element's text, or NULL when it has none. */
static char *attr(const char *tag, const char *name) {
    size_t n = strlen(name);
    for (const char *p = tag; (p = strstr(p, name)) != NULL; p += n) {
        if (p == tag || !isspace((unsigned char)p[-1])) continue;
        const char *q = p + n;
        while (isspace((unsigned char)*q)) q++;
        if (*q != '=') continue;
        q++;
        while (isspace((unsigned char)*q)) q++;
        if (*q != '"' && *q != '\'') continue;
        const char *e = strchr(q + 1, *q);
        if (!e) die("%s: the attribute %s is not closed", g_file, name);
        size_t len = (size_t)(e - q - 1);
        char *v = malloc(len + 1);
        if (!v) die("out of memory");
        memcpy(v, q + 1, len);
        v[len] = 0;
        return v;
    }
    return NULL;
}

static double number(const char *tag, const char *name, double otherwise) {
    char *v = attr(tag, name);
    if (!v) return otherwise;
    double d = strtod(v, NULL);
    free(v);
    return d;
}

static int has(const char *tag, const char *name) {
    char *v = attr(tag, name);
    int found = v != NULL;
    free(v);
    return found;
}

static void element(segs *o, const char *name, const char *tag) {
    if (!*name || !strcmp(name, "svg") || !strcmp(name, "title") || !strcmp(name, "desc")) return;
    if (has(tag, "transform")) die("%s: <%s> has a transform, which is not read", g_file, name);
    if (!strcmp(name, "path")) {
        char *d = attr(tag, "d");
        if (!d) die("%s: a path has no d", g_file);
        path(o, d);
        free(d);
    } else if (!strcmp(name, "circle")) {
        double r = number(tag, "r", 0);
        ellipse(o, number(tag, "cx", 0), number(tag, "cy", 0), r, r);
    } else if (!strcmp(name, "ellipse")) {
        ellipse(o, number(tag, "cx", 0), number(tag, "cy", 0), number(tag, "rx", 0), number(tag, "ry", 0));
    } else if (!strcmp(name, "rect")) {
        /* One radius given is both. */
        double rx = number(tag, "rx", -1), ry = number(tag, "ry", -1);
        if (rx < 0 && ry < 0) rx = ry = 0;
        else if (rx < 0) rx = ry;
        else if (ry < 0) ry = rx;
        rect(o, number(tag, "x", 0), number(tag, "y", 0), number(tag, "width", 0), number(tag, "height", 0), rx, ry);
    } else if (!strcmp(name, "line")) {
        push(o, 'M', number(tag, "x1", 0), number(tag, "y1", 0), 0, 0, 0, 0);
        push(o, 'L', number(tag, "x2", 0), number(tag, "y2", 0), 0, 0, 0, 0);
    } else if (!strcmp(name, "polyline") || !strcmp(name, "polygon")) {
        char *points = attr(tag, "points");
        if (!points) die("%s: a %s has no points", g_file, name);
        poly(o, points, name[4] == 'g');
        free(points);
    } else {
        die("%s: <%s> is not read", g_file, name);
    }
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap);
    if (!b) die("out of memory");
    for (;;) {
        size_t got = fread(b + n, 1, cap - n - 1, f);
        n += got;
        if (got == 0) break;
        if (n + 1 == cap) {
            cap *= 2;
            b = realloc(b, cap);
            if (!b) die("out of memory");
        }
    }
    fclose(f);
    b[n] = 0;
    return b;
}

/* An icon's verbs: every element of its SVG, in the document's order. */
static void flatten(segs *o, const char *file) {
    static char path_buf[512];
    snprintf(path_buf, sizeof path_buf, LUCIDE_DIR "/%s.svg", file);
    char *text = slurp(path_buf);
    if (!text) {
        snprintf(path_buf, sizeof path_buf, LOCAL_DIR "/%s.svg", file);
        text = slurp(path_buf);
    }
    if (!text) die("%s.svg is in neither " LUCIDE_DIR " nor " LOCAL_DIR " (run from the tree's root)", file);
    g_file = path_buf;
    for (const char *p = text; (p = strchr(p, '<')) != NULL; ) {
        const char *e = strchr(p, '>');
        if (!e) die("%s: an element is not closed", g_file);
        size_t len = (size_t)(e - p - 1);
        char *tag = malloc(len + 1);
        if (!tag) die("out of memory");
        memcpy(tag, p + 1, len);
        tag[len] = 0;
        char name[16];
        size_t k = 0;
        while (k < sizeof name - 1 && isalpha((unsigned char)tag[k])) { name[k] = tag[k]; k++; }
        name[k] = 0;
        element(o, name, tag);
        free(tag);
        p = e + 1;
    }
    free(text);
}

/* --- What it writes ------------------------------------------------------------------ */

static FILE *create(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) die("cannot write %s (run from the tree's root)", path);
    return f;
}

int main(void) {
    static segs per[sizeof ICONS / sizeof ICONS[0]];
    for (int i = 0; i < ICON_COUNT; i++) flatten(&per[i], ICONS[i].file);

    FILE *h = create(OUT_H);
    fputs("/* Auto-generated by tools/gen/icons.c from Lucide (ISC). Do not edit. */\n"
          "#ifndef OCP_ICONS_H\n"
          "#define OCP_ICONS_H\n"
          "#include <stdint.h>\n"
          "\n"
          "/* One stroked path verb in the 24x24 Lucide viewBox. op is an ASCII code:\n"
          " * M=move L=line C=cubic(x0,y0,x1,y1,x2,y2) Z=close. */\n"
          "typedef struct { uint8_t op; float x0, y0, x1, y1, x2, y2; } ocp_icon_seg;\n"
          "typedef struct { const ocp_icon_seg *segs; int n; } ocp_icon;\n"
          "#define OCP_ICON_VIEWBOX 24.0f\n"
          "\n"
          "enum {\n", h);
    for (int i = 0; i < ICON_COUNT; i++) fprintf(h, "    OCP_ICON_%s,\n", ICONS[i].name);
    fputs("    OCP_ICON_COUNT\n"
          "};\n"
          "\n"
          "extern const ocp_icon ocp_icons[OCP_ICON_COUNT];\n"
          "\n"
          "#endif /* OCP_ICONS_H */\n", h);
    if (fclose(h) != 0) die("cannot write " OUT_H);

    FILE *c = create(OUT_C);
    fputs("/* Auto-generated by tools/gen/icons.c from Lucide (ISC). Do not edit.\n"
          " * Lucide Icons and Contributors, ISC License; see external/lucide/LICENSE. */\n"
          "#include \"ocp/icons.h\"\n"
          "\n", c);
    for (int i = 0; i < ICON_COUNT; i++) {
        fprintf(c, "static const ocp_icon_seg SEG_%s[] = {\n", ICONS[i].name);
        for (int j = 0; j < per[i].n; j++) {
            const seg *s = &per[i].s[j];
            fprintf(c, "    { %d, %.3ff, %.3ff, %.3ff, %.3ff, %.3ff, %.3ff },\n", s->op,
                    s->v[0], s->v[1], s->v[2], s->v[3], s->v[4], s->v[5]);
        }
        fputs("};\n", c);
    }
    fputs("\nconst ocp_icon ocp_icons[OCP_ICON_COUNT] = {\n", c);
    for (int i = 0; i < ICON_COUNT; i++)
        fprintf(c, "    [OCP_ICON_%s] = { SEG_%s, %d },\n", ICONS[i].name, ICONS[i].name, per[i].n);
    fputs("};\n", c);
    if (fclose(c) != 0) die("cannot write " OUT_C);

    printf("wrote " OUT_H " and " OUT_C ":");
    for (int i = 0; i < ICON_COUNT; i++) printf(" %s=%d", ICONS[i].name, per[i].n);
    putchar('\n');
    return 0;
}
