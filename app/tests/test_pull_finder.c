#include "common.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "pull_finder.h"

#define ROW(Y1, Y2, NAME) \
    "<node text=\"\" content-desc=\"\" bounds=\"[0," #Y1 "][1080," #Y2 "]\">" \
    "<node text=\"\" content-desc=\"\" bounds=\"[0," #Y1 "][200," #Y2 "]\" />" \
    "<node text=\"" NAME "\" content-desc=\"\" " \
    "bounds=\"[200," #Y1 "][1080," #Y2 "]\" />" \
    "<node text=\"12.5 MB\" content-desc=\"\" " \
    "bounds=\"[200," #Y1 "][500," #Y2 "]\" />" \
    "</node>"

static const char *const XML =
    "<?xml version='1.0' ?><hierarchy rotation=\"0\">"
    "<node text=\"\" content-desc=\"\" bounds=\"[0,0][1080,2400]\">"
    ROW(200, 400, "Relev&#233; &amp; l&apos;ann&#xE9;e [1].pdf")
    ROW(400, 600, "&#8206;photo.jpg")
    "</node></hierarchy>";

static void test_find_from_icon(void) {
    char name[256];
    enum sc_pull_find_result r =
        sc_pull_find_name(XML, 100, 300, name, sizeof(name));
    assert(r == SC_PULL_FIND_OK);
    assert(!strcmp(name, "Relevé & l'année [1].pdf"));

    r = sc_pull_find_name(XML, 300, 500, name, sizeof(name));
    assert(r == SC_PULL_FIND_OK);
    assert(!strcmp(name, "photo.jpg"));
}

static void test_empty_area(void) {
    char name[256];
    enum sc_pull_find_result r =
        sc_pull_find_name(XML, 500, 2000, name, sizeof(name));
    assert(r == SC_PULL_FIND_NOT_FOUND);
}

static void test_quote(void) {
    char *q = sc_pull_quote_pattern("l'a [1]*$(x).pdf");
    assert(q);
    assert(!strcmp(q, "'l'\\''a \\[1\\]\\*$(x).pdf'"));
    free(q);
}

static void test_sanitize(void) {
    char name[] = "a:b?c.txt";
    sc_pull_sanitize_name(name);
    assert(!strcmp(name, "a_b_c.txt"));
}

int main(void) {
    test_find_from_icon();
    test_empty_area();
    test_quote();
    test_sanitize();
    return 0;
}
