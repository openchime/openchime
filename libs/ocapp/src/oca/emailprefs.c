/* A person's email settings in words (emailprefs.h). */
#include "oca/emailprefs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const DAY[7] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };

void oca_email_prefs_words(const ocw_email_prefs *p, char *out, size_t cap) {
    char m[16] = "off", d[64] = "off", days[32] = "";
    if (p->mentions) snprintf(m, sizeof m, "%u", p->delay_min);
    if (p->digest_days == 0x7F) snprintf(days, sizeof days, "daily");
    else if (p->digest_days == 0x3E) snprintf(days, sizeof days, "weekdays");
    else for (int i = 0; i < 7; i++)
        if (p->digest_days >> i & 1) snprintf(days + strlen(days), sizeof days - strlen(days), "%s%s", days[0] ? "," : "", DAY[i]);
    if (p->digest) snprintf(d, sizeof d, "%s %02u:%02u", days, p->digest_min / 60, p->digest_min % 60);
    snprintf(out, cap, "mentions %s; digest %s; devices %s", m, d, p->new_signin ? "on" : "off");
}

static int days_of(const char *w) {
    int bits = 0;
    if (strcmp(w, "daily") == 0) return 0x7F;
    if (strcmp(w, "weekdays") == 0) return 0x3E;
    for (; *w; w += w[3] ? 4 : 3) {
        int k = 0;
        while (k < 7 && strncmp(w, DAY[k], 3) != 0) k++;
        if (k == 7 || (w[3] && w[3] != ',')) return 0;
        bits |= 1 << k;
    }
    return bits;
}

int oca_email_prefs_read(const char *line, ocw_email_prefs *p) {
    ocw_email_prefs n = *p;
    if (strlen(line) > 200) return -1;
    while (*line) {
        char part[208], a[16] = "", b[32] = "", c[16] = "", more[2] = "";
        size_t len = strcspn(line, ";");
        snprintf(part, sizeof part, "%.*s", (int)len, line);
        line += len + (line[len] == ';');
        int got = sscanf(part, " %15s %31s %15s %1s", a, b, c, more);
        if (got < 1) continue;
        int off = strcmp(b, "off") == 0;
        if (got > 3) return -1;
        if (strcmp(a, "mentions") == 0 && got == 2) {
            int v = atoi(b);
            if (!off && v != 10 && v != 30 && v != 60 && v != 240) return -1;
            n.mentions = (uint8_t)!off;
            if (!off) n.delay_min = (uint16_t)v;
        } else if (strcmp(a, "digest") == 0 && got == 2 && off) n.digest = 0;
        else if (strcmp(a, "digest") == 0 && got >= 2) {
            int days = days_of(b), h = 0, m = 0, end = 0;
            if (!days) return -1;
            if (got == 3) {
                if (sscanf(c, "%2d:%2d%n", &h, &m, &end) != 2 || c[end] || h < 0 || h > 23 || m < 0 || m > 59) return -1;
                n.digest_min = (uint16_t)(h * 60 + m);
            }
            n.digest = 1;
            n.digest_days = (uint8_t)days;
        } else if (strcmp(a, "devices") == 0 && got == 2 && (off || strcmp(b, "on") == 0)) n.new_signin = (uint8_t)!off;
        else return -1;
    }
    *p = n;
    return 0;
}
