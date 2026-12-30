// Small helpers shared by everything: growable strings, XML and URL text.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { char *s; size_t len, cap; bool oom; } sbuf;

void sb_free(sbuf *b);
void sb_addn(sbuf *b, const char *s, size_t n);
void sb_add(sbuf *b, const char *s);
void sb_fmt(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_xml(sbuf *b, const char *s);    // XML-escaped
void sb_json(sbuf *b, const char *s);   // JSON-escaped, without the quotes
const char *sb_str(const sbuf *b);      // never NULL

char *xstrdup(const char *s);           // NULL-safe: NULL becomes ""
char *xstrndup(const char *s, size_t n);
void copy_str(char *dst, size_t cap, const char *src);  // cuts on a UTF-8 boundary

// Text of the first <name>…</name> (any namespace prefix, attributes allowed),
// unescaped once. NULL when absent; "" for <name/>. Caller frees.
char *xml_text(const char *xml, const char *name);
// Value of attr in the first <elem …>, unescaped. NULL when absent. Caller frees.
char *xml_attr(const char *xml, const char *elem, const char *attr);

void url_decode(char *s);               // in place, '+' becomes a space
// Value of key in a form-encoded body, decoded. NULL when absent. Caller frees.
char *form_value(const char *body, const char *key);

int64_t parse_clock_ms(const char *s);  // "H:MM:SS[.fff]", -1 when invalid
void format_clock(char out[16], int64_t ms);
