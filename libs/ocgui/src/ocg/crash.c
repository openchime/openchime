/* The crash breadcrumbs: a ring of what the client last did, written out when
 * it dies, and read back after a crash. */

#include "ocg/crash.h"
#include "ocg/ui.h"

#define CRUMBS 64

#define CRUMB_MAGIC 0x4F43524Bu      /* "OCRK" */

typedef struct { char text[96]; uint32_t tick; } crumb_entry;

typedef struct {
    volatile int32_t magic;
    volatile int32_t n;          /* monotonic; index = n % CRUMBS */
    volatile int32_t clean;      /* 1 once the process has exited normally */
    uint32_t pid;
    uint32_t start_tick;
    crumb_entry c[CRUMBS];
} crumb_ring;

/* The fallback is used when the mapping cannot be made, so a crumb() call is
 * always safe. It costs the post-mortem, not the live report. */
static crumb_ring  g_crumbs_local;

static crumb_ring *g_ring = &g_crumbs_local;

static char   g_ring_path[700];

void ocg_crash_crumb(const char *fmt, ...) {
    crumb_ring *r = g_ring;
    int32_t slot = __atomic_add_fetch(&r->n, 1, __ATOMIC_SEQ_CST) - 1;
    crumb_entry *c = &r->c[slot % CRUMBS];
    va_list ap; va_start(ap, fmt);
    vsnprintf(c->text, sizeof c->text - 1, fmt, ap);
    va_end(ap);
    c->text[sizeof c->text - 1] = 0;
    c->tick = (uint32_t)ocg_ui_now_ms();
}

/* Write a ring's breadcrumbs into an open report. Shared by the live crash
 * report and the post-mortem, so a report reads the same either way. */
static void crumbs_dump(FILE *f, const crumb_ring *r, uint32_t now) {
    int32_t total = r->n;
    int32_t first = total > CRUMBS ? total - CRUMBS : 0;
    fprintf(f, "-- last %ld of %ld breadcrumbs --\n", (long)(total - first), (long)total);
    for (int32_t i = first; i < total; i++) {
        const crumb_entry *c = &r->c[i % CRUMBS];
        fprintf(f, "  -%5lums %s\n", (unsigned long)(now - c->tick), c->text);
    }
}

/* Where a crash report goes: the platform's per-user data directory. */
static void crash_dir(char *out, size_t cap) {
    ocg_plat_data_dir(out, cap);
}

/* The application's half of a crash report (the platform writes the fault):
 * what the app was doing, which a bare stack cannot answer. */
static void crash_app_part(FILE *f, void *user) {
    (void)user;
    fprintf(f, "view=%d dpi=%u authed=%d\n", ocg_ui_view(), ocg_ui_dpi(),
            ocg_ui_client() && oca_client_model(ocg_ui_client()) ? oca_client_model(ocg_ui_client())->authed : 0);
    crumbs_dump(f, g_ring, (uint32_t)ocg_ui_now_ms());
}

/* Turn one ring left behind by a dead process into a report. Called for every
 * `live-*.crumbs` found at startup; the file goes either way, so a ring is
 * reported once and does not accumulate. */
static void crumbs_postmortem(const char *dir, const char *name) {
    char path[700]; snprintf(path, sizeof path, "%s%c%s", dir, OCS_PATH_SEP, name);
    FILE *in = fopen(path, "rb");
    if (!in) return;
    crumb_ring *r = calloc(1, sizeof *r);
    size_t got = r ? fread(r, 1, sizeof *r, in) : 0;
    fclose(in);
    if (r && got == sizeof *r && r->magic == (int32_t)CRUMB_MAGIC && !r->clean) {
        char out[700];
        snprintf(out, sizeof out, "%s%cpostmortem-%lu.txt", dir, OCS_PATH_SEP, (unsigned long)r->pid);
        FILE *f = fopen(out, "wb");
        if (f) {
            /* Say plainly what this is. A report with no exception record is
             * evidence of a death that ran no handler -- which is itself the
             * finding, and is why it is not silently shaped like a crash log. */
            fprintf(f, "openchime post-mortem\n");
            fprintf(f, "pid=%lu ran_for=%lums\n", (unsigned long)r->pid,
                    (unsigned long)(r->c[(r->n ? r->n - 1 : 0) % CRUMBS].tick - r->start_tick));
            fprintf(f, "the previous run ended WITHOUT a clean exit and without\n"
                       "running the exception filter: no fault was reported, so this\n"
                       "was a fastfail, a stack overflow, an external kill, or a\n"
                       "handler installed over ours. The breadcrumbs are what it was\n"
                       "doing; there is no fault address to report.\n");
            crumbs_dump(f, r, r->c[(r->n ? r->n - 1 : 0) % CRUMBS].tick);
            fclose(f);
        }
    }
    free(r);
    remove(path);
}

void ocg_crash_crumbs_start(void) {
    char dir[600]; crash_dir(dir, sizeof dir);
    ocg_plat_crash_reports(dir, crash_app_part, NULL);

    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t l = strlen(de->d_name);
            if (l > 12 && !strncmp(de->d_name, "live-", 5) && !strcmp(de->d_name + l - 7, ".crumbs"))
                crumbs_postmortem(dir, de->d_name);
        }
        closedir(d);
    }

    snprintf(g_ring_path, sizeof g_ring_path, "%s%clive-%lu.crumbs", dir, OCS_PATH_SEP,
             (unsigned long)ocg_plat_pid());
    crumb_ring *r = ocg_plat_ring_map(g_ring_path, sizeof(crumb_ring));
    if (!r) { g_ring_path[0] = 0; return; }     /* keep the static fallback */
    r->magic = (int32_t)CRUMB_MAGIC;
    r->pid = ocg_plat_pid();
    r->start_tick = (uint32_t)ocg_ui_now_ms();
    g_ring = r;
}

void ocg_crash_crumbs_clean_exit(void) {
    if (g_ring != &g_crumbs_local) {
        g_ring->clean = 1;
        ocg_plat_ring_unmap(g_ring, sizeof(crumb_ring));
        g_ring = &g_crumbs_local;
    }
    if (g_ring_path[0]) remove(g_ring_path);
}
