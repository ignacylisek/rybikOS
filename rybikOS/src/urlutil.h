// urlutil.h - tiny URL helpers shared by rfetch and the browser.
#ifndef URLUTIL_H
#define URLUTIL_H
#pragma GCC diagnostic ignored "-Wformat-truncation"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct url {
    char scheme[8];
    char host[256];
    int port;
    char path[2048];   // path + query, always starts with '/'
};

static int url_has_scheme(const char *s)
{
    if (!isalpha((unsigned char)*s))
        return 0;
    while (isalnum((unsigned char)*s) || *s == '+' || *s == '-' || *s == '.')
        s++;
    return *s == ':';
}

// http(s)://host[:port][/path][?query]  (fragment dropped)
__attribute__((unused)) static int url_parse(const char *s, struct url *u)
{
    memset(u, 0, sizeof *u);
    if (!strncasecmp(s, "http://", 7)) { strcpy(u->scheme, "http"); s += 7; u->port = 80; }
    else if (!strncasecmp(s, "https://", 8)) { strcpy(u->scheme, "https"); s += 8; u->port = 443; }
    else return -1;
    const char *end = s;
    while (*end && *end != '/' && *end != '?' && *end != '#')
        end++;
    const char *at = memchr(s, '@', end - s);   // drop user:pass@
    if (at)
        s = at + 1;
    const char *colon = NULL;
    for (const char *p = s; p < end; p++)
        if (*p == ':')
            colon = p;
    const char *hend = colon ? colon : end;
    if (hend - s <= 0 || hend - s >= (int)sizeof u->host)
        return -1;
    memcpy(u->host, s, hend - s);
    for (char *p = u->host; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    if (colon && end - colon > 1)
        u->port = atoi(colon + 1);
    if (u->port <= 0 || u->port > 65535)
        return -1;
    const char *rest = end;
    int n = 0;
    if (*rest != '/')
        u->path[n++] = '/';
    while (*rest && *rest != '#' && n < (int)sizeof u->path - 1)
        u->path[n++] = *rest++;
    u->path[n] = 0;
    return 0;
}

// remove "." and ".." segments from the path part of "/a/b/../c?query"
static void url_dots(char *path)
{
    char *q = strchr(path, '?');
    char tail[2048] = "";
    if (q) {
        snprintf(tail, sizeof tail, "%s", q);
        *q = 0;
    }
    char out[2048];
    int n = 0;
    const char *p = path;
    while (*p) {
        const char *e = p + 1;
        while (*e && *e != '/')
            e++;
        int seglen = (int)(e - p);   // includes the leading '/'
        if (seglen == 2 && p[1] == '.') {
            /* skip "/." */
        } else if (seglen == 3 && p[1] == '.' && p[2] == '.') {
            while (n > 0 && out[n - 1] != '/')
                n--;
            if (n > 0)
                n--;
        } else if (n + seglen < (int)sizeof out - 1) {
            memcpy(out + n, p, seglen);
            n += seglen;
        }
        p = e;
    }
    if (n == 0)
        out[n++] = '/';
    if (path[0] && path[strlen(path) - 1] == '/' && out[n - 1] != '/' && n < (int)sizeof out - 1)
        out[n++] = '/';
    out[n] = 0;
    snprintf(path, 2048, "%s%s", out, tail);
}

// Resolves `rel` against the absolute URL `base` into out.
static void url_join(const char *base, const char *rel, char *out, size_t outn)
{
    while (*rel == ' ' || *rel == '\t' || *rel == '\n' || *rel == '\r')
        rel++;
    if (url_has_scheme(rel)) {
        snprintf(out, outn, "%s", rel);
        return;
    }
    char scheme[16] = "http";
    const char *b = base;
    const char *sep = strstr(base, "://");
    if (sep) {
        int n = (int)(sep - base);
        if (n > 0 && n < (int)sizeof scheme) {
            memcpy(scheme, base, n);
            scheme[n] = 0;
        }
        b = sep + 3;
    }
    if (rel[0] == '/' && rel[1] == '/') {
        snprintf(out, outn, "%s:%s", scheme, rel);
        return;
    }
    const char *pstart = b;
    while (*pstart && *pstart != '/' && *pstart != '?' && *pstart != '#')
        pstart++;
    char origin[300];
    snprintf(origin, sizeof origin, "%s://%.*s", scheme, (int)(pstart - b), b);
    char basepath[2048];
    snprintf(basepath, sizeof basepath, "%s", *pstart == '/' ? pstart : (*pstart == '?' ? pstart : "/"));
    char *h = strchr(basepath, '#');
    if (h)
        *h = 0;
    char path[2100];
    if (rel[0] == '#') {
        snprintf(out, outn, "%s%s%s", origin, basepath[0] == '?' ? "/" : "", basepath);
        return;   // same document: the fragment is dropped
    }
    if (rel[0] == '/') {
        snprintf(path, sizeof path, "%s", rel);
    } else if (rel[0] == '?') {
        char *q = strchr(basepath, '?');
        if (q)
            *q = 0;
        snprintf(path, sizeof path, "%s%s", basepath[0] ? basepath : "/", rel);
    } else if (rel[0] == 0) {
        snprintf(path, sizeof path, "%s", basepath);
    } else {
        char *q = strchr(basepath, '?');
        if (q)
            *q = 0;
        char *slash = strrchr(basepath, '/');
        if (slash)
            slash[1] = 0;
        snprintf(path, sizeof path, "%s%s", basepath[0] ? basepath : "/", rel);
    }
    h = strchr(path, '#');
    if (h)
        *h = 0;
    if (strlen(path) > 2047)
        path[2047] = 0;
    url_dots(path);
    snprintf(out, outn, "%s%s", origin, path);
}
#endif
