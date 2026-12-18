#include "common.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "phone_files.h"

static void test_parse(void) {
    const char *text =
        "directory/4096/1700000000/Photos\r\n"
        "regular file/12345/1700000100/rapport final.pdf\n"
        "regular empty file/0/1700000200/vide.txt\n"
        "symbolic link/10/1700000300/x\n"        // a link to a file (-L)
        "directory/4096/1700000400/.\n"           // ignored
        "directory/4096/1700000400/..\n"          // ignored
        "garbage line\n"
        "regular file/5/abc/bad.txt\n"            // bad mtime
        "regular file/7/1700000500/a/b.txt\n"     // '/' in name kept as is
        "regular file/9/1700000600/\xc3\xa9t\xc3\xa9 '1'.jpg\n";

    struct sc_phone_listing l;
    bool ok = sc_phone_parse_listing(text, &l);
    assert(ok);
    assert(l.count == 6);
    assert(l.entries[0].is_dir && !strcmp(l.entries[0].name, "Photos"));
    assert(!l.entries[1].is_dir && l.entries[1].size == 12345);
    assert(!strcmp(l.entries[1].name, "rapport final.pdf"));
    assert(l.entries[1].mtime == 1700000100);
    assert(!strcmp(l.entries[2].name, "vide.txt"));
    assert(!strcmp(l.entries[4].name, "a/b.txt"));
    assert(!strcmp(l.entries[5].name, "\xc3\xa9t\xc3\xa9 '1'.jpg"));

    sc_phone_listing_sort(&l, SC_PHONE_SORT_NAME);
    assert(!strcmp(l.entries[0].name, "Photos")); // directories first
    assert(!strcmp(l.entries[1].name, "a/b.txt"));
    assert(!strcmp(l.entries[2].name, "rapport final.pdf"));

    sc_phone_listing_sort(&l, SC_PHONE_SORT_RECENT);
    assert(!strcmp(l.entries[0].name, "\xc3\xa9t\xc3\xa9 '1'.jpg"));

    sc_phone_listing_sort(&l, SC_PHONE_SORT_SIZE);
    assert(l.entries[0].is_dir);
    assert(!strcmp(l.entries[1].name, "rapport final.pdf")); // biggest file
    sc_phone_listing_destroy(&l);

    assert(!sc_phone_parse_listing("__NODIR__\n", &l));
    assert(sc_phone_parse_listing("", &l) && l.count == 0);
}

static void test_paths(void) {
    char *s;
    s = sc_phone_join("/sdcard", "a b"); assert(!strcmp(s, "/sdcard/a b")); free(s);
    s = sc_phone_join("/sdcard/", "x"); assert(!strcmp(s, "/sdcard/x")); free(s);
    s = sc_phone_join("/", "x"); assert(!strcmp(s, "/x")); free(s);
    s = sc_phone_parent("/sdcard/DCIM/"); assert(!strcmp(s, "/sdcard")); free(s);
    s = sc_phone_parent("/sdcard"); assert(!strcmp(s, "/")); free(s);
    s = sc_phone_parent("/"); assert(!strcmp(s, "/")); free(s);
    s = sc_phone_normalize("sdcard//"); assert(!strcmp(s, "/sdcard")); free(s);
    s = sc_phone_basename("/sdcard/DCIM/x.jpg"); assert(!strcmp(s, "x.jpg")); free(s);
    s = sc_phone_basename("/"); assert(!strcmp(s, "racine")); free(s);
}

static void test_misc(void) {
    char buf[32];
    sc_phone_human_size(0, buf, sizeof(buf)); assert(!strcmp(buf, "0 o"));
    sc_phone_human_size(1023, buf, sizeof(buf)); assert(!strcmp(buf, "1023 o"));
    sc_phone_human_size(1536, buf, sizeof(buf)); assert(!strcmp(buf, "1.5 Ko"));
    sc_phone_human_size(5LL << 30, buf, sizeof(buf)); assert(!strcmp(buf, "5.0 Go"));

    char *q = sc_phone_sh_quote("l'été [1]*$(x)");
    assert(!strcmp(q, "'l'\\''été [1]*$(x)'"));
    free(q);

    char *c = sc_phone_list_command("/sdcard/it's");
    assert(strstr(c, "cd '/sdcard/it'\\''s' 2>/dev/null"));
    assert(strstr(c, "stat -L -c '%F/%s/%Y/%n'"));
    free(c);

    char *n = sc_phone_local_name("a:b?c*.txt. ");
    assert(!strcmp(n, "a_b_c_.txt__"));
    free(n);

    char k1[17], k2[17], k3[17];
    sc_phone_cache_key("S", "/sdcard/a", 10, 20, k1);
    sc_phone_cache_key("S", "/sdcard/a", 10, 20, k2);
    sc_phone_cache_key("S", "/sdcard/a", 10, 21, k3);
    assert(!strcmp(k1, k2) && strcmp(k1, k3) && strlen(k1) == 16);
}

int main(void) {
    test_parse();
    test_paths();
    test_misc();
    return 0;
}
