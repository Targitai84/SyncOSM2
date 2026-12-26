#ifndef XMLMINI_H
#define XMLMINI_H

/*
 * Tiny XML reader for syncosm_style.xml: elements with attributes, nesting,
 * comments, <?xml?> header. No text content, no entities except &amp; &lt;
 * &gt; &quot; &apos;. The whole document becomes a flat list of elements in
 * document order with their depth.
 */

#define XML_MAX_ATTRS 24

typedef struct {
    char *name;
    int   depth;
    int   line;
    int   nattrs;
    char *key[XML_MAX_ATTRS];
    char *val[XML_MAX_ATTRS];
} xml_elem_t;

typedef struct {
    char       *buf;        /* owns all strings */
    xml_elem_t *el;
    int         nel;
    char        error[160];
} xml_doc_t;

/* 0 on success; on error doc->error says what and where */
int  xml_parse(xml_doc_t *doc, const char *text);
void xml_free(xml_doc_t *doc);
const char *xml_attr(const xml_elem_t *e, const char *key);   /* NULL if absent */

#endif
