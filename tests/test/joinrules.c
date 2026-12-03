/* OIDC join rules (AUTH.md §8.4): the rule table, default deny, and a parser that
 * refuses what it does not understand. */

#include "check.h"
#include "ocd/joinrules.h"

#include <stdio.h>
#include <string.h>

static void test_joinrules_all(void) {
    char err[128];

    /* No rules at all: nobody new joins. */
    {
        ocd_join_rules *r = ocd_join_rules_parse(NULL, err, sizeof err);
        CHECK(r != NULL);
        CHECK(ocd_join_rules_eval(r, NULL, "google", "acme.example", "a@acme.example", 1) == OCD_JOIN_DENY);
        ocd_join_rules_free(r);
        r = ocd_join_rules_parse("  ", err, sizeof err);
        CHECK(r != NULL);
        CHECK(ocd_join_rules_eval(r, NULL, "google", "acme.example", "a@acme.example", 1) == OCD_JOIN_DENY);
        ocd_join_rules_free(r);
        CHECK(ocd_join_rules_eval(NULL, NULL, "google", "acme.example", "a@acme.example", 1) == OCD_JOIN_DENY);
    }

    ocd_join_rules *r = ocd_join_rules_parse(
        "owner:Dana@Acme.example, tenant:google:acme.example,"
        "tenant:microsoft:72F988BF-86F1-41AF-91AB-2D7CD011DB47 ,domain:partner.example,",
        err, sizeof err);
    CHECK(r != NULL);
    if (!r) return;

    static const struct {
        const char *idp, *tenant, *email; int verified; ocd_join_verdict want;
    } T[] = {
        /* the owner rule: that verified address, in any letter case */
        { "google", "",  "dana@acme.example", 1, OCD_JOIN_OWNER },
        { "google", "",  "DANA@ACME.EXAMPLE", 1, OCD_JOIN_OWNER },
        /* ...and never an unverified one — it is whatever its holder typed */
        { "google", "",  "dana@acme.example", 0, OCD_JOIN_DENY },
        /* the owner rule wins over a member rule that also matches */
        { "google", "acme.example", "dana@acme.example", 1, OCD_JOIN_OWNER },
        /* tenant rules need no address at all */
        { "google", "acme.example", "", 0, OCD_JOIN_MEMBER },
        { "google", "ACME.example", NULL, 0, OCD_JOIN_MEMBER },
        { "microsoft", "72f988bf-86f1-41af-91ab-2d7cd011db47", "x@unverified.example", 0, OCD_JOIN_MEMBER },
        /* a tenant is a provider's: the same string under another provider is not it */
        { "microsoft", "acme.example", "", 0, OCD_JOIN_DENY },
        { "", "acme.example", "", 0, OCD_JOIN_DENY },
        { "google", "", "", 0, OCD_JOIN_DENY },
        { "google", "other.example", "", 0, OCD_JOIN_DENY },
        /* domain rules: a verified address at exactly that domain */
        { "google", "", "pat@partner.example", 1, OCD_JOIN_MEMBER },
        { "google", "", "pat@partner.example", 0, OCD_JOIN_DENY },
        { "google", "", "pat@sub.partner.example", 1, OCD_JOIN_DENY },
        { "google", "", "pat@notpartner.example", 1, OCD_JOIN_DENY },
        { "google", "", "partner.example@evil.example", 1, OCD_JOIN_DENY },
        /* the domain is what follows the LAST '@' */
        { "google", "", "\"a@partner.example\"@evil.example", 1, OCD_JOIN_DENY },
        /* a personal account nobody named */
        { "google", "", "someone@gmail.example", 1, OCD_JOIN_DENY },
        { NULL, NULL, NULL, 1, OCD_JOIN_DENY },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        ocd_join_verdict got = ocd_join_rules_eval(r, NULL, T[i].idp, T[i].tenant, T[i].email, T[i].verified);
        if (got != T[i].want) printf("  row %zu: got %d want %d\n", i, (int)got, (int)T[i].want);
        CHECK(got == T[i].want);
    }
    ocd_join_rules_free(r);

    /* subject: names one identity exactly -- an owner whose provider verifies
     * no address (a Microsoft work account without xms_edov) is still the owner. */
    {
        static const char *MS = "https://login.microsoftonline.com/72f988bf-86f1-41af-91ab-2d7cd011db47/v2.0";
        char rule[256], sub[256];
        snprintf(rule, sizeof rule, "subject:%s|00000000-0000-0000-66f3-3332eca7ea81,domain:partner.example", MS);
        ocd_join_rules *s1 = ocd_join_rules_parse(rule, err, sizeof err);
        CHECK(s1 != NULL);
        snprintf(sub, sizeof sub, "%s|00000000-0000-0000-66f3-3332eca7ea81", MS);
        CHECK(ocd_join_rules_eval(s1, sub, "microsoft", "x", "dana@acme.example", 0) == OCD_JOIN_OWNER);
        /* exact: another subject, another issuer, another case, or none */
        snprintf(sub, sizeof sub, "%s|00000000-0000-0000-66f3-3332eca7ea82", MS);
        CHECK(ocd_join_rules_eval(s1, sub, "microsoft", "x", "", 0) == OCD_JOIN_DENY);
        CHECK(ocd_join_rules_eval(s1, "https://accounts.google.com|00000000-0000-0000-66f3-3332eca7ea81",
                                 "google", "", "", 0) == OCD_JOIN_DENY);
        snprintf(sub, sizeof sub, "%s|00000000-0000-0000-66F3-3332ECA7EA81", MS);
        CHECK(ocd_join_rules_eval(s1, sub, "microsoft", "x", "", 0) == OCD_JOIN_DENY);
        CHECK(ocd_join_rules_eval(s1, NULL, "microsoft", "x", "", 0) == OCD_JOIN_DENY);
        /* ...and beside a member rule it wins */
        snprintf(sub, sizeof sub, "%s|00000000-0000-0000-66f3-3332eca7ea81", MS);
        CHECK(ocd_join_rules_eval(s1, sub, "microsoft", "x", "dana@partner.example", 1) == OCD_JOIN_OWNER);
        ocd_join_rules_free(s1);
    }

    /* A rule the parser does not understand stops the boot, with the rule named. */
    static const char *const BAD[] = {
        "everyone", "owner:", "owner:not-an-address", "owner:a@b@c", "owner:a b@c.example",
        "domain:", "domain:nodot", "domain:.example", "domain:a_b.example", "domain:*.example",
        "tenant:google", "tenant:google:", "tenant::acme.example",
        "domain:ok.example,alow:typo.example",
        "subject:", "subject:no-bar", "subject:|sub", "subject:https://iss|", "subject:https://iss|a b",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        err[0] = '\0';
        ocd_join_rules *b = ocd_join_rules_parse(BAD[i], err, sizeof err);
        if (b) printf("  accepted: %s\n", BAD[i]);
        CHECK(b == NULL);
        CHECK(err[0] != '\0');
        ocd_join_rules_free(b);
    }
}

int run_joinrules_tests(void) {
    printf("test_joinrules: owner/subject/tenant/domain rules, verified-address requirement, "
           "default deny, strict parse\n");
    test_joinrules_all();
    return failures;
}
