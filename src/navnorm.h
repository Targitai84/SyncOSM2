#ifndef NAVNORM_H
#define NAVNORM_H

/*
 * Search key for names: lowercase ASCII words separated by single spaces.
 * Romanian diacritics are dropped (ș->s, ă->a ...), Cyrillic is written in
 * Latin letters the way Romanian spells the same sounds (ш->s, ч->c, к->c,
 * х->h ...), and "gh"/"ch"/"k"/"q" are folded, so "Штефан чел Маре",
 * "Stefan cel Mare" and "Ștefan cel Mare" give the same key.
 */

#include <stddef.h>
#include <stdint.h>

/* returns the length written (without the terminating 0) */
size_t nav_normalize(const char *utf8, char *out, size_t cap);

/* 1 if every space-separated word of q is a prefix of some word of s
 * (both normalized). Word order does not matter. */
int nav_words_match(const char *s, const char *q);

/* Names of roads and kinds of places ("via", "street", "hotel"): useful for
 * a local search, but too common for a global word index. */
int nav_is_stopword(const char *word);

/* Bucket of a normalized token for the on-disk name index: the first three
 * letters/digits packed into bits. Tokens shorter than 3 return 0. */
uint32_t nav_token_bucket(const char *token);

#endif
