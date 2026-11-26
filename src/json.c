#include "json.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char *ws(const char *p)
{
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static __thread int keep_nl; /* json_parse_ml: \n stays a line break */

static char *parse_string(const char **pp)
{
    const char *p = *pp + 1; /* skip opening quote */
    size_t cap = 32, n = 0;
    char *out = malloc(cap);
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            switch (e) {
            case 'n': c = keep_nl ? '\n' : ' '; break;
            case 'r': case 't': c = ' '; break;
            case 'b': case 'f': c = ' '; break;
            case 'u': { /* -> UTF-8 (surrogate pairs joined) */
                unsigned v = 0;
                for (int i = 0; i < 4 && isxdigit((unsigned char)*p); i++, p++)
                    v = v * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
                if (v >= 0xD800 && v < 0xDC00 && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo = 0;
                    const char *q = p + 2;
                    int i = 0;
                    for (; i < 4 && isxdigit((unsigned char)*q); i++, q++)
                        lo = lo * 16 + (unsigned)(isdigit((unsigned char)*q) ? *q - '0' : (tolower((unsigned char)*q) - 'a' + 10));
                    if (i == 4 && lo >= 0xDC00 && lo < 0xE000) {
                        v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                        p = q;
                    }
                }
                if (v < 32 || (v >= 0xD800 && v < 0xE000)) { c = v < 32 ? ' ' : '?'; break; }
                if (v < 0x80) { c = (char)v; break; }
                if (n + 6 > cap) { cap = cap * 2 + 8; out = realloc(out, cap); }
                if (v < 0x800) {
                    out[n++] = (char)(0xC0 | (v >> 6));
                } else if (v < 0x10000) {
                    out[n++] = (char)(0xE0 | (v >> 12));
                    out[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                } else {
                    out[n++] = (char)(0xF0 | (v >> 18));
                    out[n++] = (char)(0x80 | ((v >> 12) & 0x3F));
                    out[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                }
                c = (char)(0x80 | (v & 0x3F));
                break;
            }
            default: c = e; break;
            }
        }
        if (n + 2 > cap) { cap *= 2; out = realloc(out, cap); }
        out[n++] = c;
    }
    out[n] = 0;
    if (*p == '"') p++;
    *pp = p;
    return out;
}

static jnode *parse_value(const char **pp, int depth);

static jnode *new_node(jtype t)
{
    jnode *n = calloc(1, sizeof *n);
    n->t = t;
    return n;
}

static jnode *parse_value(const char **pp, int depth)
{
    const char *p = ws(*pp);
    jnode *n = NULL;
    if (depth > 64) return NULL;
    if (*p == '{' || *p == '[') {
        int obj = *p == '{';
        char close = obj ? '}' : ']';
        n = new_node(obj ? J_OBJ : J_ARR);
        jnode **tail = &n->child;
        p = ws(p + 1);
        if (*p == close) { *pp = p + 1; return n; }
        for (;;) {
            char *key = NULL;
            p = ws(p);
            if (obj) {
                if (*p != '"') goto fail;
                key = parse_string(&p);
                p = ws(p);
                if (*p != ':') { free(key); goto fail; }
                p++;
            }
            jnode *c = parse_value(&p, depth + 1);
            if (!c) { free(key); goto fail; }
            c->key = key;
            *tail = c;
            tail = &c->next;
            p = ws(p);
            if (*p == ',') { p++; continue; }
            if (*p == close) { p++; break; }
            goto fail;
        }
    } else if (*p == '"') {
        n = new_node(J_STR);
        n->str = parse_string(&p);
    } else if (!strncmp(p, "true", 4)) {
        n = new_node(J_BOOL); n->num = 1; p += 4;
    } else if (!strncmp(p, "false", 5)) {
        n = new_node(J_BOOL); p += 5;
    } else if (!strncmp(p, "null", 4)) {
        n = new_node(J_NULL); p += 4;
    } else if (*p == '-' || isdigit((unsigned char)*p)) {
        char *e;
        n = new_node(J_NUM);
        n->num = strtod(p, &e);
        p = e;
    } else {
        return NULL;
    }
    *pp = p;
    return n;
fail:
    json_free(n);
    return NULL;
}

jnode *json_parse(const char *s, const char **end)
{
    const char *p = s;
    jnode *n = parse_value(&p, 0);
    if (end) *end = p;
    return n;
}

jnode *json_parse_ml(const char *s, const char **end)
{
    keep_nl = 1;
    jnode *n = json_parse(s, end);
    keep_nl = 0;
    return n;
}

void json_free(jnode *n)
{
    while (n) {
        jnode *next = n->next;
        json_free(n->child);
        free(n->key);
        free(n->str);
        free(n);
        n = next;
    }
}

jnode *json_get(const jnode *obj, const char *key)
{
    if (!obj || obj->t != J_OBJ) return NULL;
    for (jnode *c = obj->child; c; c = c->next)
        if (c->key && !strcmp(c->key, key)) return c;
    return NULL;
}

const char *json_str(const jnode *obj, const char *key, const char *def)
{
    jnode *n = json_get(obj, key);
    return n && n->t == J_STR ? n->str : def;
}

double json_num(const jnode *obj, const char *key, double def)
{
    jnode *n = json_get(obj, key);
    return n && (n->t == J_NUM || n->t == J_BOOL) ? n->num : def;
}

int json_len(const jnode *arr)
{
    int k = 0;
    if (arr && (arr->t == J_ARR || arr->t == J_OBJ))
        for (jnode *c = arr->child; c; c = c->next) k++;
    return k;
}

jnode *json_at(const jnode *arr, int i)
{
    if (!arr) return NULL;
    for (jnode *c = arr->child; c; c = c->next)
        if (i-- == 0) return c;
    return NULL;
}
