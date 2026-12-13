#include "pull_finder.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 8192
#define NAME_MAX_LEN 512

struct node {
    int parent; // -1 for a top-level node
    int x1, y1, x2, y2;
    // start of the tag in the XML
    const char *tag;
    const char *end;
};

// Return a pointer to the raw (escaped) value of an attribute, or NULL
static const char *
get_attr(const struct node *n, const char *attr, size_t *len) {
    size_t attr_len = strlen(attr);
    const char *p = n->tag;
    while (p < n->end) {
        const char *eq = memchr(p, '=', n->end - p);
        if (!eq || eq + 1 >= n->end || eq[1] != '"') {
            return NULL;
        }
        const char *value = eq + 2;
        const char *quote = memchr(value, '"', n->end - value);
        if (!quote) {
            return NULL;
        }
        if ((size_t) (eq - p) >= attr_len
                && !memcmp(eq - attr_len, attr, attr_len)
                && eq[-(int) attr_len - 1] == ' ') {
            *len = quote - value;
            return value;
        }
        p = quote + 1;
    }
    return NULL;
}

static size_t
put_utf8(char *out, unsigned long c) {
    if (c < 0x80) {
        out[0] = (char) c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char) (0xC0 | (c >> 6));
        out[1] = (char) (0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char) (0xE0 | (c >> 12));
        out[1] = (char) (0x80 | ((c >> 6) & 0x3F));
        out[2] = (char) (0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char) (0xF0 | (c >> 18));
    out[1] = (char) (0x80 | ((c >> 12) & 0x3F));
    out[2] = (char) (0x80 | ((c >> 6) & 0x3F));
    out[3] = (char) (0x80 | (c & 0x3F));
    return 4;
}

// Decode XML entities and remove the invisible direction marks that some file
// managers insert around names
static bool
decode(const char *s, size_t len, char *out, size_t out_len) {
    static const struct {
        const char *entity;
        char c;
    } entities[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
        {"&quot;", '"'}, {"&apos;", '\''},
    };

    const char *end = s + len;
    size_t j = 0;
    unsigned long high = 0; // pending UTF-16 high surrogate
    while (s < end) {
        if (j + 5 > out_len) {
            return false; // too long
        }

        unsigned long c = 0;
        bool is_code_point = false;
        if (*s == '&') {
            if (end - s > 3 && s[1] == '#') {
                char *stop;
                bool hex = s[2] == 'x';
                c = strtoul(s + (hex ? 3 : 2), &stop, hex ? 16 : 10);
                if (*stop == ';' && stop < end && c && c <= 0x10FFFF) {
                    is_code_point = true;
                    s = stop + 1;
                }
            }
            if (!is_code_point) {
                for (size_t i = 0; i < ARRAY_LEN(entities); ++i) {
                    size_t n = strlen(entities[i].entity);
                    if ((size_t) (end - s) >= n
                            && !memcmp(s, entities[i].entity, n)) {
                        c = (unsigned char) entities[i].c;
                        is_code_point = true;
                        s += n;
                        break;
                    }
                }
            }
        }

        if (!is_code_point) {
            // direction marks and isolates, in UTF-8
            if (end - s >= 3 && (unsigned char) s[0] == 0xE2
                    && (((unsigned char) s[1] == 0x80
                            && ((unsigned char) s[2] == 0x8E
                             || (unsigned char) s[2] == 0x8F
                             || ((unsigned char) s[2] >= 0xAA
                              && (unsigned char) s[2] <= 0xAE)))
                        || ((unsigned char) s[1] == 0x81
                            && (unsigned char) s[2] >= 0xA6
                            && (unsigned char) s[2] <= 0xA9))) {
                s += 3;
                continue;
            }
            out[j++] = *s++; // raw byte
            continue;
        }

        if (c >= 0xD800 && c < 0xDC00) {
            high = c;
            continue;
        }
        if (c >= 0xDC00 && c < 0xE000) {
            if (!high) {
                continue;
            }
            c = 0x10000 + ((high - 0xD800) << 10) + (c - 0xDC00);
        }
        high = 0;
        if ((c >= 0x200E && c <= 0x200F) || (c >= 0x202A && c <= 0x202E)
                || (c >= 0x2066 && c <= 0x2069)) {
            continue;
        }
        j += put_utf8(&out[j], c);
    }
    assert(j < out_len);
    out[j] = '\0';
    return true;
}

// A filename must have an extension (1 to 8 alphanumeric chars, at least one
// letter), so that sizes ("12.5 MB") or dates are not mistaken for names
static bool
looks_like_filename(const char *s) {
    if (strchr(s, '/') || strchr(s, '\n') || strchr(s, '\r')) {
        return false;
    }
    const char *dot = strrchr(s, '.');
    if (!dot || dot == s) {
        return false;
    }
    size_t len = strlen(dot + 1);
    if (!len || len > 8) {
        return false;
    }
    bool has_letter = false;
    for (const char *p = dot + 1; *p; ++p) {
        bool letter = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z');
        if (!letter && !(*p >= '0' && *p <= '9')) {
            return false;
        }
        has_letter |= letter;
    }
    return has_letter;
}

static int
parse_nodes(const char *xml, struct node *nodes) {
    int count = 0;
    int current = -1;
    const char *p = xml;
    while ((p = strchr(p, '<'))) {
        if (!strncmp(p, "</node>", 7)) {
            if (current != -1) {
                current = nodes[current].parent;
            }
            p += 7;
            continue;
        }
        if (strncmp(p, "<node ", 6)) {
            ++p;
            continue;
        }
        // '>' is always escaped in attribute values
        const char *end = strchr(p, '>');
        if (!end || count == MAX_NODES) {
            break;
        }

        struct node *n = &nodes[count];
        n->parent = current;
        n->tag = p;
        n->end = end;

        size_t len;
        const char *bounds = get_attr(n, "bounds", &len);
        if (!bounds || sscanf(bounds, "[%d,%d][%d,%d]",
                              &n->x1, &n->y1, &n->x2, &n->y2) != 4) {
            n->x1 = n->y1 = n->x2 = n->y2 = 0;
        }

        if (end[-1] != '/') {
            current = count;
        }
        ++count;
        p = end + 1;
    }
    return count;
}

static bool
is_descendant(const struct node *nodes, int node, int ancestor) {
    while (node != -1) {
        if (node == ancestor) {
            return true;
        }
        node = nodes[node].parent;
    }
    return false;
}

static enum sc_pull_find_result
find_in_subtree(const struct node *nodes, int count, int root, char *name,
                size_t len) {
    static const char *const attrs[] = {"text", "content-desc"};
    bool found = false;
    // the descendants immediately follow their ancestor
    for (int i = root; i < count && is_descendant(nodes, i, root); ++i) {
        for (size_t a = 0; a < ARRAY_LEN(attrs); ++a) {
            size_t value_len;
            const char *value = get_attr(&nodes[i], attrs[a], &value_len);
            char decoded[NAME_MAX_LEN];
            if (!value || !decode(value, value_len, decoded, sizeof(decoded))
                    || !looks_like_filename(decoded)) {
                continue;
            }
            if (found) {
                if (strcmp(name, decoded)) {
                    return SC_PULL_FIND_AMBIGUOUS;
                }
            } else if (strlen(decoded) < len) {
                strcpy(name, decoded);
                found = true;
            }
        }
    }
    return found ? SC_PULL_FIND_OK : SC_PULL_FIND_NOT_FOUND;
}

enum sc_pull_find_result
sc_pull_find_name(const char *xml, int x, int y, char *name, size_t len) {
    struct node *nodes = malloc(MAX_NODES * sizeof(*nodes));
    if (!nodes) {
        return SC_PULL_FIND_NOT_FOUND;
    }

    int count = parse_nodes(xml, nodes);
    int screen_height = 0;
    int hit = -1;
    long hit_area = 0;
    for (int i = 0; i < count; ++i) {
        const struct node *n = &nodes[i];
        if (n->y2 > screen_height) {
            screen_height = n->y2;
        }
        if (x >= n->x1 && x < n->x2 && y >= n->y1 && y < n->y2) {
            long area = (long) (n->x2 - n->x1) * (n->y2 - n->y1);
            if (hit == -1 || area <= hit_area) {
                hit = i;
                hit_area = area;
            }
        }
    }

    enum sc_pull_find_result result = SC_PULL_FIND_NOT_FOUND;
    // Walk up from the innermost node, but stop at the size of a list item (do
    // not pick a file when the user pressed on an empty area)
    while (hit != -1 && result == SC_PULL_FIND_NOT_FOUND
            && nodes[hit].y2 - nodes[hit].y1 <= screen_height * 35 / 100) {
        result = find_in_subtree(nodes, count, hit, name, len);
        hit = nodes[hit].parent;
    }

    free(nodes);
    return result;
}

char *
sc_pull_quote_pattern(const char *name) {
    // worst case: each char becomes '\'' (4 chars), plus 2 quotes and '\0'
    char *out = malloc(strlen(name) * 4 + 3);
    if (!out) {
        return NULL;
    }

    char *p = out;
    *p++ = '\'';
    for (; *name; ++name) {
        if (*name == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
            continue;
        }
        if (strchr("*?[]\\", *name)) {
            *p++ = '\\'; // escape for the "find" glob
        }
        *p++ = *name;
    }
    *p++ = '\'';
    *p = '\0';
    return out;
}

void
sc_pull_sanitize_name(char *name) {
    for (; *name; ++name) {
        if ((unsigned char) *name < 32 || strchr("<>:\"/\\|?*", *name)) {
            *name = '_';
        }
    }
}
