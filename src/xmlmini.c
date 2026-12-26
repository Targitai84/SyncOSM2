/*
 * xmlmini.c -- see xmlmini.h.
 */

#include "xmlmini.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
static int is_name(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == ':' || c == '.';
}

/* decode the five predefined entities in place */
static void unescape(char *s)
{
    char *w = s;
    while (*s) {
        if (*s == '&') {
            if (!strncmp(s, "&amp;", 5)) { *w++ = '&'; s += 5; continue; }
            if (!strncmp(s, "&lt;", 4)) { *w++ = '<'; s += 4; continue; }
            if (!strncmp(s, "&gt;", 4)) { *w++ = '>'; s += 4; continue; }
            if (!strncmp(s, "&quot;", 6)) { *w++ = '"'; s += 6; continue; }
            if (!strncmp(s, "&apos;", 6)) { *w++ = '\''; s += 6; continue; }
        }
        *w++ = *s++;
    }
    *w = '\0';
}

static int line_of(const char *start, const char *p)
{
    int n = 1;
    while (start < p) if (*start++ == '\n') n++;
    return n;
}

int xml_parse(xml_doc_t *doc, const char *text)
{
    char *p, *start;
    int depth = 0, cap = 0;
    char *stack[128];
    size_t len = strlen(text);

    memset(doc, 0, sizeof(*doc));
    doc->buf = (char *)malloc(len + 1);
    if (!doc->buf) { snprintf(doc->error, sizeof(doc->error), "out of memory"); return -1; }
    memcpy(doc->buf, text, len + 1);
    start = p = doc->buf;

    while (*p) {
        if (*p != '<') { p++; continue; }               /* text content is ignored */
        if (!strncmp(p, "<!--", 4)) {
            char *e = strstr(p + 4, "-->");
            if (!e) { snprintf(doc->error, sizeof(doc->error), "line %d: unclosed comment", line_of(start, p)); return -1; }
            p = e + 3;
            continue;
        }
        if (p[1] == '?' || p[1] == '!') {               /* <?xml ...?>, <!DOCTYPE> */
            char *e = strchr(p, '>');
            if (!e) { snprintf(doc->error, sizeof(doc->error), "line %d: unclosed declaration", line_of(start, p)); return -1; }
            p = e + 1;
            continue;
        }
        if (p[1] == '/') {                              /* closing tag */
            char *e = strchr(p, '>');
            if (!e) { snprintf(doc->error, sizeof(doc->error), "line %d: unclosed tag", line_of(start, p)); return -1; }
            {
                char *name = p + 2, *q = name;
                while (is_name(*q)) q++;
                if (depth == 0 || q == name || strlen(stack[depth - 1]) != (size_t)(q - name) ||
                    memcmp(stack[depth - 1], name, (size_t)(q - name)) != 0) {
                    snprintf(doc->error, sizeof(doc->error), "line %d: mismatched closing tag", line_of(start, p));
                    return -1;
                }
                while (q < e && is_space(*q)) q++;
                if (q != e) { snprintf(doc->error, sizeof(doc->error), "line %d: bad closing tag", line_of(start, p)); return -1; }
                depth--;
            }
            p = e + 1;
            continue;
        }
        {
            xml_elem_t *el;
            int self_close = 0;
            p++;
            if (!is_name(*p)) { snprintf(doc->error, sizeof(doc->error), "line %d: bad tag", line_of(start, p)); return -1; }
            if (doc->nel >= cap) {
                int nc = cap ? cap * 2 : 128;
                xml_elem_t *ne = (xml_elem_t *)realloc(doc->el, (size_t)nc * sizeof(xml_elem_t));
                if (!ne) { snprintf(doc->error, sizeof(doc->error), "out of memory"); return -1; }
                doc->el = ne;
                cap = nc;
            }
            el = &doc->el[doc->nel];
            memset(el, 0, sizeof(*el));
            el->line = line_of(start, p);
            el->depth = depth;
            el->name = p;
            while (is_name(*p)) p++;
            for (;;) {
                char *k, q;
                while (is_space(*p)) p++;
                if (*p == '/' && p[1] == '>') { *p = '\0'; p += 2; self_close = 1; break; }
                if (*p == '>') { *p = '\0'; p++; break; }
                if (!*p) { snprintf(doc->error, sizeof(doc->error), "line %d: unclosed tag", el->line); return -1; }
                if (!is_name(*p)) {
                    snprintf(doc->error, sizeof(doc->error), "line %d: bad attribute", line_of(start, p));
                    return -1;
                }
                k = p;
                while (is_name(*p)) p++;
                if (*p != '=') {
                    snprintf(doc->error, sizeof(doc->error), "line %d: attribute without value", line_of(start, p));
                    return -1;
                }
                *p++ = '\0';
                q = *p;
                if (q != '"' && q != '\'') {
                    snprintf(doc->error, sizeof(doc->error), "line %d: attribute value must be quoted", line_of(start, p));
                    return -1;
                }
                p++;
                if (el->nattrs >= XML_MAX_ATTRS) {
                    snprintf(doc->error, sizeof(doc->error), "line %d: too many attributes", el->line);
                    return -1;
                }
                el->key[el->nattrs] = k;
                el->val[el->nattrs++] = p;
                while (*p && *p != q) p++;
                if (!*p) { snprintf(doc->error, sizeof(doc->error), "line %d: unterminated value", el->line); return -1; }
                *p++ = '\0';
            }
            /* terminate the element name (it may still run into a space) */
            {
                char *n = el->name;
                while (is_name(*n)) n++;
                *n = '\0';
            }
            {
                int a;
                for (a = 0; a < el->nattrs; a++) unescape(el->val[a]);
            }
            doc->nel++;
            if (!self_close) {
                if (depth >= (int)(sizeof(stack) / sizeof(stack[0]))) {
                    snprintf(doc->error, sizeof(doc->error), "line %d: nesting too deep", el->line);
                    return -1;
                }
                stack[depth++] = el->name;
            }
        }
    }
    if (depth != 0) { snprintf(doc->error, sizeof(doc->error), "document ends inside an element (depth %d)", depth); return -1; }
    return 0;
}

void xml_free(xml_doc_t *doc)
{
    free(doc->buf);
    free(doc->el);
    memset(doc, 0, sizeof(*doc));
}

const char *xml_attr(const xml_elem_t *e, const char *key)
{
    int i;
    for (i = 0; i < e->nattrs; i++)
        if (!strcmp(e->key[i], key)) return e->val[i];
    return NULL;
}
