/*
 * navnorm.c -- name normalization for search (see navnorm.h).
 */

#include "navnorm.h"

#include <stdint.h>
#include <string.h>

static int utf8_next(const unsigned char **ps)
{
    const unsigned char *s = *ps;
    int c = s[0];
    if (c < 0x80) { *ps = s + 1; return c; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *ps = s + 2;
        return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *ps = s + 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { *ps = s + 4; return 0xFFFD; }
    *ps = s + 1;
    return 0xFFFD;
}

/* Cyrillic а..я (0x430..0x44F) */
static const char *const k_cyr[32] = {
    "a", "b", "v", "g", "d", "e", "z", "z", "i", "i", "c", "l", "m", "n", "o", "p",
    "r", "s", "t", "u", "f", "h", "c", "c", "s", "s", "", "i", "", "e", "iu", "ia"
};

/* one code point -> ASCII (may be empty or 2 letters); " " for separators */
static const char *map_cp(int c, char *buf)
{
    buf[1] = '\0';
    if (c >= 'A' && c <= 'Z') c += 32;
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { buf[0] = (char)c; return buf; }
    if (c < 0x80) return " ";
    if (c >= 0x410 && c <= 0x42F) c += 0x20;             /* Cyrillic upper -> lower */
    if (c >= 0x400 && c <= 0x40F) c += 0x50;
    if (c >= 0x430 && c <= 0x44F) return k_cyr[c - 0x430];
    switch (c) {
    case 0x450: case 0x451: case 0x454: return "e";      /* ѐ ё є */
    case 0x452: return "d";                              /* ђ */
    case 0x453: return "g";                              /* ѓ */
    case 0x455: case 0x45F: return "dz";                 /* ѕ џ */
    case 0x456: case 0x457: case 0x45D: return "i";      /* і ї ѝ */
    case 0x458: return "j";                              /* ј */
    case 0x459: return "lj";                             /* љ */
    case 0x45A: return "nj";                             /* њ */
    case 0x45B: case 0x45C: return "c";                  /* ћ ќ */
    case 0x45E: return "u";                              /* ў */
    case 0x491: return "g";                              /* ґ */
    }
    /* Latin-1 supplement and Latin Extended-A */
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) c += 0x20;
    if (c >= 0xE0 && c <= 0xE5) return "a";
    if (c == 0xE6) return "ae";
    if (c == 0xE7) return "c";
    if (c >= 0xE8 && c <= 0xEB) return "e";
    if (c >= 0xEC && c <= 0xEF) return "i";
    if (c == 0xF1) return "n";
    if ((c >= 0xF2 && c <= 0xF6) || c == 0xF8) return "o";
    if (c >= 0xF9 && c <= 0xFC) return "u";
    if (c == 0xFD || c == 0xFF) return "i";
    if (c == 0xDF) return "s";
    if (c >= 0x100 && c <= 0x17F) {
        int b = c & ~1;                                  /* pairs upper/lower */
        if (b <= 0x104) return "a";
        if (b <= 0x10C) return "c";
        if (b <= 0x110) return "d";
        if (b <= 0x11A) return "e";
        if (b <= 0x122) return "g";
        if (b <= 0x126) return "h";
        if (b <= 0x130 || c == 0x131) return "i";
        if (b == 0x134) return "j";
        if (b == 0x136) return "c";
        if (c >= 0x139 && c <= 0x142) return "l";
        if (c >= 0x143 && c <= 0x14B) return "n";
        if (b <= 0x150) return "o";
        if (b == 0x152) return "oe";
        if (b <= 0x158) return "r";
        if (b <= 0x160) return "s";
        if (b <= 0x166) return "t";
        if (b <= 0x172) return "u";
        if (b == 0x174) return "v";
        if (b == 0x176 || c == 0x178) return "i";
        return "z";
    }
    if (c == 0x218 || c == 0x219) return "s";            /* Ș ș (comma below) */
    if (c == 0x21A || c == 0x21B) return "t";            /* Ț ț */
    if (c == 0x2019 || c == 0x27 || c == 0x2BC) return "";   /* apostrophes join */
    return " ";
}

size_t nav_normalize(const char *utf8, char *out, size_t cap)
{
    char tmp[512], buf[4];
    size_t n = 0, o = 0, i;
    const unsigned char *s = (const unsigned char *)utf8;
    if (cap == 0) return 0;
    while (*s && n + 3 < sizeof(tmp)) {
        const char *m = map_cp(utf8_next(&s), buf);
        while (*m && n + 1 < sizeof(tmp)) tmp[n++] = *m++;
    }
    tmp[n] = '\0';
    /* folds: k q -> c, y -> i, w -> v, dj -> d, gh ch sh zh -> g c s z; spaces collapsed */
    for (i = 0; i < n && o + 1 < cap; i++) {
        char c = tmp[i];
        if (c == 'k' || c == 'q') c = 'c';
        else if (c == 'y') c = 'i';
        else if (c == 'w') c = 'v';
        else if (c == 'h' && o > 0 && (out[o - 1] == 'g' || out[o - 1] == 'c' || out[o - 1] == 's' || out[o - 1] == 'z')) continue;
        else if (c == 'j' && o > 0 && out[o - 1] == 'd') continue;   /* Serbian dj = đ */
        if (c == ' ') {
            if (o == 0 || out[o - 1] == ' ') continue;
        }
        out[o++] = c;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = '\0';
    return o;
}

static int word_prefix_in(const char *s, const char *w, size_t wl)
{
    const char *p = s;
    while (*p) {
        if (strncmp(p, w, wl) == 0) return 1;
        p = strchr(p, ' ');
        if (!p) break;
        p++;
    }
    return 0;
}

int nav_words_match(const char *s, const char *q)
{
    while (*q) {
        const char *e = strchr(q, ' ');
        size_t wl = e ? (size_t)(e - q) : strlen(q);
        if (wl && !word_prefix_in(s, q, wl)) return 0;
        if (!e) break;
        q = e + 1;
    }
    return 1;
}

/* Words that add no information to a name search. This list deliberately
 * contains only generic road types and kinds of places: a local search still
 * matches them, but indexing "via"/"street"/"hotel" would make a handful of
 * huge postings. A name made only of such words is simply not in the index. */
static const char *const k_stop[] = {
    "street",
    "road",
    "avenue",
    "boulevard",
    "lane",
    "drive",
    "way",
    "place",
    "square",
    "highway",
    "motorway",
    "alley",
    "st",
    "rd",
    "ave",
    "blvd",
    "ln",
    "dr",
    "pl",
    "sq",
    "hwy",
    "strada",
    "stradela",
    "bulevardul",
    "bulevard",
    "bdul",
    "bd",
    "calea",
    "soseaua",
    "sosea",
    "aleea",
    "piata",
    "piateta",
    "splaiul",
    "splai",
    "intrarea",
    "intrare",
    "fundatura",
    "drumul",
    "drum",
    "ulita",
    "via",
    "viale",
    "piazza",
    "piazzale",
    "corso",
    "vicolo",
    "largo",
    "lungomare",
    "contrada",
    "salita",
    "discesa",
    "traversa",
    "borgo",
    "calata",
    "fondamenta",
    "ulitsa",
    "ulica",
    "ulice",
    "prospekt",
    "pereulok",
    "shosse",
    "shosa",
    "shose",
    "naberezhnaya",
    "ploshchad",
    "ploshad",
    "bulvar",
    "proezd",
    "tupik",
    "strasse",
    "gasse",
    "allee",
    "platz",
    "weg",
    "ring",
    "damm",
    "steig",
    "chaussee",
    "rue",
    "chemin",
    "route",
    "impasse",
    "quai",
    "cours",
    "passage",
    "calle",
    "avenida",
    "paseo",
    "carretera",
    "camino",
    "ronda",
    "travesia",
    "callejon",
    "glorieta",
    "rua",
    "praca",
    "estrada",
    "travessa",
    "alameda",
    "aleja",
    "plac",
    "osiedle",
    "droga",
    "ulicy",
    "sokak",
    "sokagi",
    "cadde",
    "caddesi",
    "bulvari",
    "mahallesi",
    "straat",
    "laan",
    "plein",
    "gracht",
    "gatan",
    "gata",
    "vagen",
    "torg",
    "platsen",
    "namesti",
    "trida",
    "tridy",
    "utca",
    "korut",
    "hotel",
    "hotelul",
    "hostel",
    "restaurant",
    "restaurantul",
    "restaurace",
    "cafe",
    "cafeneaua",
    "cafeteria",
    "pizzeria",
    "pharmacy",
    "farmacia",
    "farmacie",
    "apotheke",
    "bank",
    "banca",
    "museum",
    "muzeu",
    "muzeul",
    "school",
    "scoala",
    "liceul",
    "hospital",
    "spital",
    "spitalul",
    "church",
    "biserica",
    "cathedral",
    "catedrala",
    "mosque",
    "station",
    "gara",
    "airport",
    "aeroport",
    "airportul",
    "university",
    "universitatea",
    "college",
    "colegiu",
    "library",
    "biblioteca",
    "theater",
    "teatrul",
    "cinema",
    "stadium",
    "stadion",
    "police",
    "politia",
    "posta",
    "parking",
    "parcare",
    "supermarket",
    "magazin",
    "market",
    "mall",
    "center",
    "centru",
    "centrul",
    "office",
    "oficiul",
    "company",
    "compania",
    "petrol",
    "benzinarie",
    "cel",
    "cea",
    "cei",
    "cele",
    "the",
    "der",
    "die",
    "das",
    "dem",
    "den",
    "des",
    "zur",
    "zum",
    "del",
    "della",
    "dei",
    "degli",
    "delle",
    "los",
    "las",
    "dos",
    "saint",
    "sainte",
    "santa",
    "santo"
};

int nav_is_stopword(const char *word)
{
    size_t i, n = strlen(word);
    for (i = 0; i < sizeof(k_stop) / sizeof(k_stop[0]); i++)
        if (strlen(k_stop[i]) == n && !memcmp(k_stop[i], word, n)) return 1;
    return 0;
}

uint32_t nav_token_bucket(const char *token)
{
    uint32_t k = 0;
    int i;
    for (i = 0; i < 3; i++) {
        unsigned char c = (unsigned char)token[i];
        uint32_t v;
        if (c >= 'a' && c <= 'z') v = (uint32_t)(c - 'a');
        else if (c >= '0' && c <= '9') v = 26u + (uint32_t)(c - '0');
        else return 0;
        k = (k << 6) | v;
    }
    return k ? k : 1;                 /* bucket 0 stays unused */
}
