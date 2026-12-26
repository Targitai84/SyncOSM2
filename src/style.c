/*
 * style.c -- map style from syncosm_style.xml.
 */

#include "style.h"
#include "xmlmini.h"
#include "smformat.h"
#include "text.h"
#include "navlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define MAX_TYPES  512
#define MAX_LAYERS 96

extern const char g_style_default_xml[];        /* style_default.c, generated */

typedef struct {
    char          name[32];
    uint32_t      background;
    style_layer_t layers[MAX_LAYERS];
    int           nlayers;
    text_class_t  text[TC_COUNT];
    uint32_t      car_fill, car_outline, car_stale;
} theme_t;

typedef struct { uint32_t type; int group; } type_map_t;

static style_group_t g_groups[STYLE_MAX_GROUPS];
static type_map_t    g_types[MAX_TYPES];
static int           g_ntypes;
static theme_t       g_themes[STYLE_MAX_THEMES];
static int           g_nthemes;
static int           g_cur;
static char          g_source[256];

const style_group_t *g_style_groups = g_groups;
int                  g_style_ngroups;
const style_layer_t *g_style_layers;
int                  g_style_nlayers;

/* text.c keeps the active label classes; defaults until a theme sets them */
static const text_class_t k_text_default[TC_COUNT] = {
    { 11.0f, 1.6f, 0.10f, 0xFF606060u, 0xF0FFFFFFu },
    { 13.0f, 1.3f, 0.25f, 0xFF808080u, 0xD0FFFFFFu },
    { 13.0f, 1.8f, 0.15f, 0xFF303030u, 0xF0FFFFFFu },
    { 13.0f, 1.6f, 0.10f, 0xFF3A6EA5u, 0xE8FFFFFFu },
    { 14.0f, 2.0f, 0.20f, 0xFF333333u, 0xF0FFFFFFu },
    { 17.0f, 2.2f, 0.35f, 0xFF222222u, 0xF0FFFFFFu },
    { 22.0f, 2.6f, 0.45f, 0xFF111111u, 0xF0FFFFFFu },
};

/* ------------------------------------------------------------ parsing */

static int parse_color(const char *s, uint32_t *out)
{
    char *end;
    unsigned long v;
    size_t n;
    if (!s || s[0] != '#') return -1;
    n = strlen(s + 1);
    if (n != 6 && n != 8) return -1;
    {
        size_t i;
        for (i = 1; i <= n; i++) {
            char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return -1;
        }
    }
    v = strtoul(s + 1, &end, 16);
    if (*end) return -1;
    if (n == 6) *out = 0xFF000000u | (uint32_t)v;
    else if (n == 8) *out = (uint32_t)v;
    else return -1;
    return 0;
}

/* "3@12,18@18" or "2" */
static int parse_width(const char *s, float *za, float *wa, float *zb, float *wb)
{
    float a, b, c, d;
    if (!s) return -1;
    if (sscanf(s, "%f@%f,%f@%f", &a, &b, &c, &d) == 4 && a > 0 && c > 0 && b != d) {
        *wa = a; *za = b; *wb = c; *zb = d;
        return 0;
    }
    if (sscanf(s, "%f", &a) == 1 && a > 0) {
        *wa = *wb = a; *za = 12; *zb = 18;
        return 0;
    }
    return -1;
}

static float attr_f(const xml_elem_t *e, const char *k, float def)
{
    const char *v = xml_attr(e, k);
    return v ? (float)atof(v) : def;
}

static int group_by_name(const char *n)
{
    int i;
    if (!n) return -1;
    for (i = 0; i < g_style_ngroups; i++) if (!strcmp(g_groups[i].name, n)) return i;
    return -1;
}

/* a class name of the map format (smformat.h), "ramp" for motorway_link
 * and the like (SC_COUNT); 0 if unknown */
uint32_t style_class_by_name(const char *name)
{
    int i;
    if (!strcmp(name, "ramp")) return SC_COUNT;
    for (i = 1; i < SC_COUNT; i++) if (!strcmp(k_sm_classes[i].name, name)) return (uint32_t)i;
    return 0;
}

static int cmp_type(const void *a, const void *b)
{
    uint32_t x = ((const type_map_t *)a)->type, y = ((const type_map_t *)b)->type;
    return x < y ? -1 : x > y ? 1 : 0;
}

static int text_kind(const char *k)
{
    if (!k) return -1;
    if (!strcmp(k, "house")) return TC_HOUSE;
    if (!strcmp(k, "arrow")) return TC_ARROW;
    if (!strcmp(k, "street")) return TC_STREET;
    if (!strcmp(k, "river")) return TC_RIVER;
    if (!strcmp(k, "town-s")) return TC_TOWN_S;
    if (!strcmp(k, "town-m")) return TC_TOWN_M;
    if (!strcmp(k, "town-l")) return TC_TOWN_L;
    return -1;
}

#define FAIL(...) do { snprintf(err, errcap, __VA_ARGS__); return -1; } while (0)

static int build(const xml_doc_t *doc, char *err, size_t errcap)
{
    int i, in_groups = 0, groups_depth = -1;
    theme_t *th = NULL;
    int theme_depth = -1;

    g_style_ngroups = 0;
    g_ntypes = 0;
    g_nthemes = 0;

    if (doc->nel == 0 || strcmp(doc->el[0].name, "syncosm-style") != 0)
        FAIL("root element must be <syncosm-style>");

    for (i = 1; i < doc->nel; i++) {
        const xml_elem_t *e = &doc->el[i];
        if (in_groups && e->depth <= groups_depth) in_groups = 0;
        if (th && e->depth <= theme_depth) th = NULL;

        if (!strcmp(e->name, "groups")) { in_groups = 1; groups_depth = e->depth; continue; }

        if (!strcmp(e->name, "group")) {
            style_group_t *g;
            const char *n = xml_attr(e, "name"), *k = xml_attr(e, "kind"), *t = xml_attr(e, "types");
            char list[2048], *tok, *save = NULL;
            if (!in_groups) FAIL("line %d: <group> outside <groups>", e->line);
            if (!n || !k || !t) FAIL("line %d: <group> needs name, kind and types", e->line);
            if (strlen(n) >= sizeof(g_groups[0].name) || strlen(t) >= sizeof(list))
                FAIL("line %d: group name or types list too long", e->line);
            if (g_style_ngroups >= STYLE_MAX_GROUPS) FAIL("line %d: more than %d groups", e->line, STYLE_MAX_GROUPS);
            if (group_by_name(n) >= 0) FAIL("line %d: group '%s' defined twice", e->line, n);
            g = &g_groups[g_style_ngroups];
            memset(g, 0, sizeof(*g));
            snprintf(g->name, sizeof(g->name), "%s", n);
            if (!strcmp(k, "area")) g->kind = GEOM_POLY;
            else if (!strcmp(k, "line")) g->kind = GEOM_LINE;
            else FAIL("line %d: kind must be area or line", e->line);
            g->rank = (int)attr_f(e, "road-rank", 0);
            g->waterway = (int)attr_f(e, "waterway", 0);
            snprintf(list, sizeof(list), "%s", t);
            for (tok = strtok_r(list, ", \t\r\n", &save); tok; tok = strtok_r(NULL, ", \t\r\n", &save)) {
                uint32_t v = style_class_by_name(tok);
                int j;
                if (!v) FAIL("line %d: unknown map class '%s'", e->line, tok);
                for (j = 0; j < g_ntypes; j++)
                    if (g_types[j].type == v) FAIL("line %d: type '%s' is in two groups", e->line, tok);
                if (g_ntypes >= MAX_TYPES) FAIL("line %d: too many types", e->line);
                g_types[g_ntypes].type = v;
                g_types[g_ntypes].group = g_style_ngroups;
                g_ntypes++;
            }
            g_style_ngroups++;
            continue;
        }

        if (!strcmp(e->name, "theme")) {
            const char *n = xml_attr(e, "name");
            if (!n) FAIL("line %d: <theme> needs a name", e->line);
            if (strlen(n) >= sizeof(g_themes[0].name)) FAIL("line %d: theme name too long", e->line);
            if (g_nthemes >= STYLE_MAX_THEMES) FAIL("line %d: more than %d themes", e->line, STYLE_MAX_THEMES);
            th = &g_themes[g_nthemes++];
            memset(th, 0, sizeof(*th));
            theme_depth = e->depth;
            snprintf(th->name, sizeof(th->name), "%s", n);
            th->background = 0xFFF2EFE9u;
            if (xml_attr(e, "background") && parse_color(xml_attr(e, "background"), &th->background))
                FAIL("line %d: bad background colour", e->line);
            memcpy(th->text, k_text_default, sizeof(th->text));
            th->car_fill = 0xFF1A73E8u;
            th->car_outline = 0xFFFFFFFFu;
            th->car_stale = 0xFF8A8F98u;
            continue;
        }

        if (!strcmp(e->name, "area") || !strcmp(e->name, "line") || !strcmp(e->name, "casing")) {
            style_layer_t *L;
            int g = group_by_name(xml_attr(e, "group"));
            uint32_t c;
            if (!th) FAIL("line %d: <%s> outside <theme>", e->line, e->name);
            if (g < 0) FAIL("line %d: unknown group '%s'", e->line, xml_attr(e, "group") ? xml_attr(e, "group") : "");
            if (th->nlayers >= MAX_LAYERS) FAIL("line %d: too many layers in theme '%s'", e->line, th->name);
            if (parse_color(xml_attr(e, "color"), &c)) FAIL("line %d: missing or bad color", e->line);
            L = &th->layers[th->nlayers];
            memset(L, 0, sizeof(*L));
            L->group = g;
            L->rgb = c & 0xFFFFFFu;
            L->zmin = attr_f(e, "zoom", 0);
            L->fill_layer = -1;
            if (!strcmp(e->name, "area")) {
                if (g_groups[g].kind != GEOM_POLY) FAIL("line %d: <area> needs an area group", e->line);
                L->pass = PASS_FILL;
            } else if (!strcmp(e->name, "line")) {
                if (g_groups[g].kind != GEOM_LINE) FAIL("line %d: <line> needs a line group", e->line);
                L->pass = PASS_LINE;
                if (parse_width(xml_attr(e, "width"), &L->za, &L->wa, &L->zb, &L->wb))
                    FAIL("line %d: missing or bad width (e.g. \"3@12,18@18\")", e->line);
                L->wmin = attr_f(e, "min-width", 0.6f);
                if (xml_attr(e, "low-color")) {
                    uint32_t lc;
                    if (parse_color(xml_attr(e, "low-color"), &lc)) FAIL("line %d: bad low-color", e->line);
                    L->rgb_low = lc & 0xFFFFFFu;
                    if (L->rgb_low == 0) L->rgb_low = 0x010101;   /* 0 means "none" */
                    L->zoom_hi_color = attr_f(e, "low-below", 0);
                }
            } else {
                if (g_groups[g].kind != GEOM_LINE) FAIL("line %d: <casing> needs a line group", e->line);
                L->pass = PASS_CASING;
                L->extra = attr_f(e, "extra", 1.0f);
            }
            th->nlayers++;
            continue;
        }

        if (!strcmp(e->name, "label")) {
            int k = text_kind(xml_attr(e, "kind"));
            text_class_t *tc;
            if (!th) FAIL("line %d: <label> outside <theme>", e->line);
            if (k < 0) FAIL("line %d: unknown label kind", e->line);
            tc = &th->text[k];
            tc->px = attr_f(e, "size", tc->px);
            tc->halo_px = attr_f(e, "halo-width", tc->halo_px);
            tc->weight = attr_f(e, "weight", tc->weight);
            if (xml_attr(e, "color") && parse_color(xml_attr(e, "color"), &tc->fill)) FAIL("line %d: bad color", e->line);
            if (xml_attr(e, "halo") && parse_color(xml_attr(e, "halo"), &tc->halo)) FAIL("line %d: bad halo", e->line);
            continue;
        }

        if (!strcmp(e->name, "car")) {
            if (!th) FAIL("line %d: <car> outside <theme>", e->line);
            if (xml_attr(e, "color") && parse_color(xml_attr(e, "color"), &th->car_fill)) FAIL("line %d: bad color", e->line);
            if (xml_attr(e, "outline") && parse_color(xml_attr(e, "outline"), &th->car_outline)) FAIL("line %d: bad outline", e->line);
            if (xml_attr(e, "stale") && parse_color(xml_attr(e, "stale"), &th->car_stale)) FAIL("line %d: bad stale", e->line);
            continue;
        }

        FAIL("line %d: unknown element <%s>", e->line, e->name);
    }

    if (g_style_ngroups == 0) FAIL("no <group> elements");
    if (g_nthemes == 0) FAIL("no <theme> elements");

    /* casings take their width from the <line> of the same group */
    {
        int t, a, b;
        for (t = 0; t < g_nthemes; t++) {
            theme_t *T = &g_themes[t];
            for (a = 0; a < T->nlayers; a++) {
                if (T->layers[a].pass != PASS_CASING) continue;
                for (b = 0; b < T->nlayers; b++)
                    if (T->layers[b].pass == PASS_LINE && T->layers[b].group == T->layers[a].group) {
                        T->layers[a].fill_layer = b;
                        break;
                    }
                if (T->layers[a].fill_layer < 0)
                    FAIL("theme '%s': casing of group '%s' has no <line> of that group",
                         T->name, g_groups[T->layers[a].group].name);
            }
        }
    }
    qsort(g_types, (size_t)g_ntypes, sizeof(type_map_t), cmp_type);
    return 0;
}

static int load_text(const char *text, const char *source)
{
    xml_doc_t doc;
    char err[200];
    if (xml_parse(&doc, text) != 0) {
        navlog("style: %s: XML error: %s", source, doc.error);
        xml_free(&doc);
        return -1;
    }
    if (build(&doc, err, sizeof(err)) != 0) {
        navlog("style: %s: %s", source, err);
        xml_free(&doc);
        return -1;
    }
    xml_free(&doc);
    snprintf(g_source, sizeof(g_source), "%s", source);
    return 0;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 4 * 1024 * 1024) { fclose(f); return NULL; }
    buf = (char *)malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    if (buf) buf[n] = '\0';
    fclose(f);
    return buf;
}

int style_load(const char *const *paths, int npaths)
{
    int i, ok = -1;
    for (i = 0; i < npaths && ok != 0; i++) {
        char *t;
        if (!paths[i]) continue;
        t = read_file(paths[i]);
        if (!t) continue;
        ok = load_text(t, paths[i]);
        free(t);
    }
    if (ok != 0) {
        navlog("style: using the built-in style");
        if (load_text(g_style_default_xml, "built-in") != 0) return -1;
    }
    g_cur = 0;
    g_style_layers = g_themes[0].layers;
    g_style_nlayers = g_themes[0].nlayers;
    memcpy(g_text_classes, g_themes[0].text, sizeof(g_themes[0].text));
    {
        char names[128];
        style_theme_names(names, sizeof(names));
        navlog("style: %s: %d groups, %d classes, themes: %s", g_source, g_style_ngroups, g_ntypes, names);
    }
    return 0;
}

int style_set_theme(const char *name)
{
    int i;
    for (i = 0; i < g_nthemes; i++) {
        if (strcmp(g_themes[i].name, name) != 0) continue;
        if (i != g_cur) {
            g_cur = i;
            g_style_layers = g_themes[i].layers;
            g_style_nlayers = g_themes[i].nlayers;
            memcpy(g_text_classes, g_themes[i].text, sizeof(g_themes[i].text));
            navlog("style: theme '%s'", name);
        }
        return 0;
    }
    return -1;
}

const char *style_theme(void) { return g_nthemes ? g_themes[g_cur].name : ""; }

int style_theme_names(char *buf, int cap)
{
    int i, n = 0;
    buf[0] = '\0';
    for (i = 0; i < g_nthemes && n < cap; i++)
        n += snprintf(buf + n, (size_t)(cap - n), "%s%s", i ? "," : "", g_themes[i].name);
    return n;
}

int style_group_of_type(uint32_t type)
{
    int lo = 0, hi = g_ntypes - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_types[mid].type == type) return g_types[mid].group;
        if (g_types[mid].type < type) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

uint32_t style_background(void) { return g_nthemes ? g_themes[g_cur].background & 0xFFFFFFu : 0xF2EFE9u; }

float style_line_width(const style_layer_t *l, float zoom)
{
    float w;
    if (l->pass == PASS_CASING) {
        const style_layer_t *f = &g_style_layers[l->fill_layer];
        return style_line_width(f, zoom) + 2.0f * l->extra;
    }
    if (l->wa <= 0.0f) return 1.0f;
    if (l->wb == l->wa || l->zb == l->za) w = l->wa;
    else w = l->wa * (float)pow((double)(l->wb / l->wa), (double)((zoom - l->za) / (l->zb - l->za)));
    if (w < l->wmin) w = l->wmin;
    if (w > l->wb * 3.0f) w = l->wb * 3.0f;     /* zoom 20: roads keep growing */
    return w;
}

uint32_t style_color(const style_layer_t *l, float zoom)
{
    if (l->rgb_low && zoom < l->zoom_hi_color) return l->rgb_low;
    return l->rgb;
}

int style_road_rank(int group) { return group >= 0 && group < g_style_ngroups ? g_groups[group].rank : 0; }
int style_is_waterway(int group) { return group >= 0 && group < g_style_ngroups ? g_groups[group].waterway : 0; }

void style_car_colors(uint32_t *fill, uint32_t *outline, uint32_t *stale)
{
    *fill = g_themes[g_cur].car_fill;
    *outline = g_themes[g_cur].car_outline;
    *stale = g_themes[g_cur].car_stale;
}
