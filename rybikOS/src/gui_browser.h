// gui_browser.h - the web browser: a text-and-links browser (no images, no JavaScript, no CSS).
// Pages are fetched by the rfetch helper program (HTTP/HTTPS), parsed here into a flat list of words,
// links and form fields, laid out for the window width and drawn with the built-in font.
// Included by rgui.c (single translation unit).
#include "urlutil.h"

#define BR_MAXITEMS 400000
#define BR_MAXBODY (9L * 1024 * 1024)
#define LINKCOL RGB(130, 185, 255)

enum { IT_WORD, IT_BREAK, IT_NL, IT_HR, IT_INPUT, IT_BULLET, IT_IMG, IT_VIDEO };
enum { BF_SP = 1, BF_GAP = 2, BF_UL = 4 };
enum { IK_TEXT, IK_PASSWORD, IK_SUBMIT, IK_CHECK, IK_HIDDEN };

struct bitem {
    unsigned char type, scale, flags, kind;
    uint32_t color;
    int s, len;          /* text in the arena (words, bullets); for inputs: s = index into binputs */
    short ind, brk;
    short aw, ah;        /* pictures: width and height given in the page (0 = not given) */
    int alt;             /* pictures: alt text in the arena (length in len) */
    int link;
    int x, y, w, h;      /* filled in by the layout */
};

struct binput {
    char name[64], val[200];
    int kind, form, size, checked, vlen, item;
};
struct bform { char action[1100]; int post; };

/* the page being shown */
static struct bitem *bit;
static int nbit, capbit;
static char *arena;
static size_t alen, acap;
static char **blinks;
static int nblinks, capblinks;
static struct binput *binps;
static int nbinps, capbinps;
static struct bform *bforms;
static int nbforms, capbforms;
static char btitle[200];
static char bbase[2100];          /* base URL for relative links */
static int bdoc_h, blayout_w = -1, bscroll, bview_h = 100;
static int bdraw_focused;
static int bfocus_item = -1;      /* focused link or input (Tab / click) */
static int bfocus;                /* 0 page, 1 address bar, 2 form field */
static int bhover_drawn = -2;

/* parser state */
static int p_bold, p_ital, p_code, p_ul, p_pre, p_quote, p_list_n, p_title, p_ind, p_form = -1, p_psp, p_gap;
static int p_link = -1, p_hstyle;
static int p_ordered[16], p_count[16];
static uint32_t p_hcol;
static char p_skip[16];
static int p_skip_depth;
static int p_invid = -1;          /* inside <video>/<audio>: the video index (its fallback text is not shown) */
#include "gui_media.h"

static void *grow(void *p, size_t *cap, size_t need, size_t esz)
{
    if (need <= *cap)
        return p;
    size_t nc = *cap ? *cap * 2 : 256;
    while (nc < need)
        nc *= 2;
    void *n = realloc(p, nc * esz);
    if (!n)
        return NULL;
    *cap = nc;
    return n;
}

static void links_free(void)
{
    for (int i = 0; i < nblinks; i++) { free(blinks[i]); blinks[i] = NULL; }
    nblinks = 0;
}

static void doc_clear(void)
{
    links_free();
    bimgs_free();
    media_free();
    p_invid = -1;
    nbit = 0; alen = 0; nbinps = 0; nbforms = 0;
    bscroll = 0; bdoc_h = 0; blayout_w = -1; bfocus_item = -1; bhover_drawn = -2;
    btitle[0] = 0;
    p_bold = p_ital = p_code = p_ul = p_pre = p_quote = p_list_n = p_title = p_ind = p_psp = p_gap = 0;
    p_form = -1; p_link = -1; p_hstyle = 0; p_skip[0] = 0; p_skip_depth = 0;
}

static struct bitem *add_item(int type)
{
    if (nbit >= BR_MAXITEMS)
        return NULL;
    size_t cap = (size_t)capbit;
    struct bitem *n = grow(bit, &cap, (size_t)nbit + 1, sizeof *bit);
    if (!n)
        return NULL;
    bit = n;
    capbit = (int)cap;
    struct bitem *it = &bit[nbit++];
    memset(it, 0, sizeof *it);
    it->type = (unsigned char)type;
    it->scale = 1;
    it->link = -1;
    it->ind = (short)p_ind;
    it->color = C_TEXT;
    return it;
}

static void block_break(int n)
{
    if (nbit == 0)
        return;
    struct bitem *last = &bit[nbit - 1];
    if (last->type == IT_BREAK) {
        if (n > last->brk) last->brk = (short)n;
        return;
    }
    struct bitem *it = add_item(IT_BREAK);
    if (it)
        it->brk = (short)n;
    p_psp = 0;
}

static uint32_t style_color(void)
{
    if (p_link >= 0) return LINKCOL;
    if (p_hstyle) return p_hcol;
    if (p_pre || p_code) return RGB(170, 225, 170);
    if (p_bold) return RGB(255, 255, 255);
    if (p_ital) return RGB(215, 205, 150);
    if (p_quote) return C_DIM;
    return C_TEXT;
}

static const char *arena_add(const char *s, int len, int *off)
{
    size_t c = acap;
    char *n = grow(arena, &c, alen + (size_t)len + 1, 1);
    if (!n)
        return NULL;
    arena = n;
    acap = c;
    memcpy(arena + alen, s, (size_t)len);
    arena[alen + (size_t)len] = 0;
    *off = (int)alen;
    alen += (size_t)len + 1;
    return arena + *off;
}

/* one word (already UTF-8) -> items, transliterated to ASCII, long words cut into pieces */
static void emit_word(const char *w, int wl, int pre)
{
    if (p_invid >= 0)
        return;
    char *tmp = malloc((size_t)wl * 3 + 8);
    if (!tmp)
        return;
    char *src = malloc((size_t)wl + 1);
    if (!src) { free(tmp); return; }
    memcpy(src, w, (size_t)wl);
    src[wl] = 0;
    utf8_ascii(src, tmp, (size_t)wl * 3 + 8);
    free(src);
    int tl = (int)strlen(tmp), piece = pre ? 120 : 70;
    for (int pos = 0; pos < tl || (pos == 0 && tl == 0); pos += piece) {
        int n = imin(piece, tl - pos);
        if (n <= 0)
            break;
        struct bitem *it = add_item(IT_WORD);
        if (!it)
            break;
        int off;
        arena_add(tmp + pos, n, &off);
        it->s = off;
        it->len = n;
        it->scale = (unsigned char)(p_hstyle == 2 ? 2 : 1);
        it->color = style_color();
        it->flags = (unsigned char)((pos == 0 && p_psp ? BF_SP : 0) | (pos == 0 && p_gap ? BF_GAP : 0) | (p_link >= 0 || p_ul ? BF_UL : 0));
        it->link = p_link;
        p_psp = 0;
        p_gap = 0;
    }
    free(tmp);
}

static int ent_lookup(const char *name, int nl)
{
    static const char *const l1[64] = {"Agrave", "Aacute", "Acirc", "Atilde", "Auml", "Aring", "AElig", "Ccedil", "Egrave", "Eacute", "Ecirc", "Euml", "Igrave", "Iacute", "Icirc", "Iuml",
        "ETH", "Ntilde", "Ograve", "Oacute", "Ocirc", "Otilde", "Ouml", "times", "Oslash", "Ugrave", "Uacute", "Ucirc", "Uuml", "Yacute", "THORN", "szlig",
        "agrave", "aacute", "acirc", "atilde", "auml", "aring", "aelig", "ccedil", "egrave", "eacute", "ecirc", "euml", "igrave", "iacute", "icirc", "iuml",
        "eth", "ntilde", "ograve", "oacute", "ocirc", "otilde", "ouml", "divide", "oslash", "ugrave", "uacute", "ucirc", "uuml", "yacute", "thorn", "yuml"};
    static const struct { const char *n; int cp; } t[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 160}, {"copy", 169}, {"reg", 174},
        {"trade", 0x2122}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026}, {"laquo", 171}, {"raquo", 187},
        {"bull", 0x2022}, {"middot", 183}, {"euro", 0x20AC}, {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C},
        {"rdquo", 0x201D}, {"larr", 0x2190}, {"rarr", 0x2192}, {"deg", 176}, {"plusmn", 177}, {"sect", 167}, {"para", 182},
        {"shy", 173}, {"thinsp", 0x2009}, {"ensp", 0x2002}, {"emsp", 0x2003}, {"zwnj", 0x200B}, {"zwj", 0x200B},
        {"Scaron", 0x160}, {"scaron", 0x161}, {"Zcaron", 0x17D}, {"zcaron", 0x17E}, {"OElig", 0x152}, {"oelig", 0x153}, {NULL, 0}};
    for (int i = 0; i < 64; i++)
        if ((int)strlen(l1[i]) == nl && !strncmp(l1[i], name, (size_t)nl))
            return 0xC0 + i;
    for (int i = 0; t[i].n; i++)
        if ((int)strlen(t[i].n) == nl && !strncmp(t[i].n, name, (size_t)nl))
            return t[i].cp;
    return -1;
}

static int put_utf8(char *o, int cp)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

/* decodes &entities; in place-safe copy; returns the new length */
static int decode_entities(const char *in, int n, char *out)
{
    int o = 0;
    for (int i = 0; i < n;) {
        if (in[i] != '&') { out[o++] = in[i++]; continue; }
        int j = i + 1, cp = -1;
        if (j < n && in[j] == '#') {
            j++;
            int hex = j < n && (in[j] == 'x' || in[j] == 'X');
            if (hex) j++;
            long v = 0;
            int digits = 0;
            while (j < n && digits < 8 && (hex ? isxdigit((unsigned char)in[j]) : isdigit((unsigned char)in[j]))) {
                v = v * (hex ? 16 : 10) + (isdigit((unsigned char)in[j]) ? in[j] - '0' : (tolower((unsigned char)in[j]) - 'a' + 10));
                j++; digits++;
            }
            if (digits && v > 0 && v < 0x110000) cp = (int)v;
        } else {
            int k = j;
            while (k < n && k - j < 10 && isalnum((unsigned char)in[k])) k++;
            if (k > j) { cp = ent_lookup(in + j, k - j); j = k; }
        }
        if (cp >= 0) {
            if (j < n && in[j] == ';') j++;
            o += put_utf8(out + o, cp);
            i = j;
        } else
            out[o++] = in[i++];
    }
    return o;
}

/* text between tags */
static void text_chunk(const char *p, int n)
{
    if (n <= 0)
        return;
    char *dec = malloc((size_t)n + 8);
    if (!dec)
        return;
    int dn = decode_entities(p, n, dec);
    if (p_title) {
        size_t l = strlen(btitle);
        for (int i = 0; i < dn && l + 2 < sizeof btitle; i++)
            btitle[l++] = (dec[i] == '\n' || dec[i] == '\r' || dec[i] == '\t') ? ' ' : dec[i];
        btitle[l] = 0;
        free(dec);
        return;
    }
    if (p_pre) {
        int i = 0;
        while (i <= dn) {
            int e = i;
            while (e < dn && dec[e] != '\n')
                e++;
            int len = e - i;
            if (len > 0 && dec[i + len - 1] == '\r') len--;
            if (len > 0) {
                char *ln = malloc((size_t)len * 4 + 8);
                if (ln) {
                    int o = 0;
                    for (int k = 0; k < len; k++) {
                        if (dec[i + k] == '\t') { for (int t = 0; t < 4; t++) ln[o++] = ' '; }
                        else ln[o++] = dec[i + k];
                    }
                    p_psp = 0;
                    emit_word(ln, o, 1);
                    free(ln);
                }
            }
            if (e < dn) {
                struct bitem *it = add_item(IT_NL);
                if (it) it->ind = (short)p_ind;
            }
            i = e + 1;
        }
        free(dec);
        return;
    }
    int i = 0;
    while (i < dn) {
        while (i < dn && (dec[i] == ' ' || dec[i] == '\n' || dec[i] == '\t' || dec[i] == '\r' || dec[i] == '\f')) { p_psp = 1; i++; }
        int s = i;
        while (i < dn && !(dec[i] == ' ' || dec[i] == '\n' || dec[i] == '\t' || dec[i] == '\r' || dec[i] == '\f')) i++;
        if (i > s)
            emit_word(dec + s, i - s, 0);
    }
    free(dec);
}

/* ---- tags */
static int attr_get(const char *tag, int tl, const char *name, char *out, size_t on)
{
    out[0] = 0;
    int nl = (int)strlen(name);
    int i = 0;
    while (i < tl && !isspace((unsigned char)tag[i]) && tag[i] != '/') i++;   /* skip the tag name */
    while (i < tl) {
        while (i < tl && (isspace((unsigned char)tag[i]) || tag[i] == '/')) i++;
        int s = i;
        while (i < tl && !isspace((unsigned char)tag[i]) && tag[i] != '=' && tag[i] != '/') i++;
        int an = i - s;
        while (i < tl && isspace((unsigned char)tag[i])) i++;
        char val[2200];
        int vl = 0, has = 0;
        if (i < tl && tag[i] == '=') {
            has = 1;
            i++;
            while (i < tl && isspace((unsigned char)tag[i])) i++;
            if (i < tl && (tag[i] == '"' || tag[i] == '\'')) {
                char q = tag[i++];
                int vs = i;
                while (i < tl && tag[i] != q) i++;
                vl = imin(i - vs, (int)sizeof val - 1);
                memcpy(val, tag + vs, (size_t)vl);
                if (i < tl) i++;
            } else {
                int vs = i;
                while (i < tl && !isspace((unsigned char)tag[i])) i++;
                vl = imin(i - vs, (int)sizeof val - 1);
                memcpy(val, tag + vs, (size_t)vl);
            }
        }
        val[vl] = 0;
        if (an == nl && !strncasecmp(tag + s, name, (size_t)nl)) {
            char *d = malloc((size_t)vl + 8);
            if (d) {
                int dl = decode_entities(val, vl, d);
                d[dl] = 0;
                snprintf(out, on, "%s", has ? d : "");
                free(d);
            }
            return 1;
        }
        if (an == 0)
            i++;
    }
    return 0;
}

static int new_link(const char *href)
{
    if (nblinks >= 30000)
        return -1;
    size_t cap = (size_t)capblinks;
    char **n = grow(blinks, &cap, (size_t)nblinks + 1, sizeof *blinks);
    if (!n)
        return -1;
    blinks = n;
    capblinks = (int)cap;
    char abs_[2300];
    url_join(bbase, href, abs_, sizeof abs_);
    blinks[nblinks] = strdup(abs_);
    return blinks[nblinks] ? nblinks++ : -1;
}

static int new_input(const char *name, const char *val, int kind, int size, int checked)
{
    size_t cap = (size_t)capbinps;
    struct binput *n = grow(binps, &cap, (size_t)nbinps + 1, sizeof *binps);
    if (!n)
        return -1;
    binps = n;
    capbinps = (int)cap;
    struct binput *b = &binps[nbinps];
    memset(b, 0, sizeof *b);
    snprintf(b->name, sizeof b->name, "%.63s", name);
    snprintf(b->val, sizeof b->val, "%.199s", val);
    b->vlen = (int)strlen(b->val);
    b->kind = kind;
    b->form = p_form;
    b->size = size;
    b->checked = checked;
    return nbinps++;
}

static void list_push(int ordered)
{
    if (p_list_n < 15) {
        p_ordered[p_list_n] = ordered;
        p_count[p_list_n] = 0;
        p_list_n++;
    }
    p_ind++;
}

static void list_pop(void)
{
    if (p_list_n > 0)
        p_list_n--;
    if (p_ind > 0)
        p_ind--;
}

static int tag_is(const char *a, int al, const char *b) { return (int)strlen(b) == al && !strncasecmp(a, b, (size_t)al); }

/* handles one tag: name (lowercased in nm), closing?, whole tag text for attributes */
static void do_tag(const char *tag, int tl, const char *nm, int closing)
{
    char v[2200];
    int nl = (int)strlen(nm);
#define IS(x) tag_is(nm, nl, x)
    if (p_skip[0]) {   /* inside something hidden: only track nesting of the same tag */
        if (IS(p_skip)) {
            if (closing) { if (--p_skip_depth <= 0) p_skip[0] = 0; }
            else p_skip_depth++;
        }
        return;
    }
    if (!closing) {
        if (IS("iframe") && attr_get(tag, tl, "src", v, sizeof v) && v[0] && strncasecmp(v, "about:", 6) && strncasecmp(v, "javascript:", 11)) {
            /* embedded pages (video players...) cannot run here: offer a link to them */
            int l = new_link(v);
            if (l >= 0) {
                char host[120] = "", lab[200];
                const char *h = strstr(v, "://");
                h = h ? h + 3 : v;
                size_t k = 0;
                while (h[k] && h[k] != '/' && h[k] != '?' && k + 1 < sizeof host) { host[k] = h[k]; k++; }
                host[k] = 0;
                snprintf(lab, sizeof lab, "[embedded content from %.100s: open it]", host[0] ? host : "another site");
                int sl = p_link; uint32_t sc = p_hcol; int sh = p_hstyle;
                p_link = l; p_hstyle = 1; p_hcol = LINKCOL;
                block_break(0);
                emit_word(lab, (int)strlen(lab), 0);
                block_break(0);
                p_link = sl; p_hcol = sc; p_hstyle = sh;
            }
        }
        static const char *const skipt[] = {"script", "style", "noscript", "template", "svg", "iframe", "object", "canvas", "select", "map", "math", NULL};
        for (int i = 0; skipt[i]; i++)
            if (IS(skipt[i])) {
                snprintf(p_skip, sizeof p_skip, "%s", skipt[i]);
                p_skip_depth = 1;
                return;
            }
        char st[300];
        int hid = attr_get(tag, tl, "hidden", st, sizeof st);
        if (attr_get(tag, tl, "style", st, sizeof st)) {
            char *c = st, *o = st;
            for (; *c; c++) if (!isspace((unsigned char)*c)) *o++ = (char)tolower((unsigned char)*c);
            *o = 0;
            if (strstr(st, "display:none") || strstr(st, "visibility:hidden"))
                hid = 1;
        }
        if (hid && !IS("br") && !IS("hr") && !IS("img") && !IS("input") && !IS("meta") && !IS("link")) {
            snprintf(p_skip, sizeof p_skip, "%.15s", nm);
            p_skip_depth = 1;
            return;
        }
    }
    if (IS("title")) { p_title = !closing; return; }
    if (IS("base") && !closing) {
        if (attr_get(tag, tl, "href", v, sizeof v) && v[0]) {
            char nb[2100];
            url_join(bbase, v, nb, sizeof nb);
            snprintf(bbase, sizeof bbase, "%s", nb);
        }
        return;
    }
    if (IS("br")) { struct bitem *it = add_item(IT_NL); if (it) it->ind = (short)p_ind; p_psp = 0; return; }
    if (IS("hr")) { block_break(0); add_item(IT_HR); block_break(0); return; }
    if (IS("p") || IS("blockquote") || IS("pre") || IS("table") || IS("ul") || IS("ol") || IS("dl") || IS("figure") || IS("details") || IS("fieldset")) {
        if (IS("pre")) p_pre += closing ? (p_pre > 0 ? -1 : 0) : 1;
        if (IS("blockquote")) { if (closing) { if (p_quote > 0) { p_quote--; if (p_ind > 0) p_ind--; } } else { p_quote++; p_ind++; } }
        if (IS("ul") || IS("ol")) { if (closing) list_pop(); else list_push(IS("ol")); }
        block_break(IS("ul") || IS("ol") ? (p_list_n > (closing ? 0 : 1) ? 0 : 1) : 1);
        return;
    }
    if (IS("div") || IS("section") || IS("article") || IS("header") || IS("footer") || IS("main") || IS("aside") || IS("nav") ||
        IS("tr") || IS("center") || IS("dt") || IS("dd") || IS("address") || IS("figcaption") || IS("summary") || IS("caption") || IS("form") || IS("thead") || IS("tbody") || IS("tfoot")) {
        if (IS("form")) {
            if (closing) p_form = -1;
            else {
                size_t cap = (size_t)capbforms;
                struct bform *nf = grow(bforms, &cap, (size_t)nbforms + 1, sizeof *bforms);
                if (nf) {
                    bforms = nf; capbforms = (int)cap;
                    struct bform *f = &bforms[nbforms];
                    memset(f, 0, sizeof *f);
                    attr_get(tag, tl, "action", v, sizeof v);
                    char abs_[2300];
                    url_join(bbase, v, abs_, sizeof abs_);
                    snprintf(f->action, sizeof f->action, "%.1099s", abs_);
                    attr_get(tag, tl, "method", v, sizeof v);
                    f->post = !strcasecmp(v, "post");
                    p_form = nbforms++;
                }
            }
        }
        block_break(0);
        return;
    }
    if (IS("td") || IS("th")) {
        if (!closing) p_gap = 1;
        if (IS("th")) p_bold += closing ? (p_bold > 0 ? -1 : 0) : 1;
        return;
    }
    if (nl == 2 && nm[0] == 'h' && nm[1] >= '1' && nm[1] <= '6') {
        if (closing) { p_hstyle = 0; block_break(1); }
        else {
            block_break(2);
            p_hstyle = nm[1] == '1' ? 2 : 1;
            p_hcol = nm[1] == '1' ? RGB(255, 255, 255) : nm[1] == '2' ? RGB(255, 215, 120) : RGB(150, 220, 255);
        }
        return;
    }
    if (IS("li")) {
        if (closing) return;
        block_break(0);
        char mark[16] = "*";
        if (p_list_n > 0 && p_ordered[p_list_n - 1])
            snprintf(mark, sizeof mark, "%d.", ++p_count[p_list_n - 1]);
        struct bitem *it = add_item(IT_BULLET);
        if (it) {
            int off;
            arena_add(mark, (int)strlen(mark), &off);
            it->s = off;
            it->len = (int)strlen(mark);
            it->color = C_DIM;
            if (p_ind == 0) it->ind = 1;
        }
        p_psp = 0;
        return;
    }
    if (IS("a")) {
        if (closing) { p_link = -1; return; }
        if (attr_get(tag, tl, "href", v, sizeof v) && v[0] && v[0] != '#' && strncasecmp(v, "javascript:", 11))
            p_link = new_link(v);
        return;
    }
    if (IS("b") || IS("strong")) { p_bold += closing ? (p_bold > 0 ? -1 : 0) : 1; return; }
    if (IS("i") || IS("em") || IS("cite") || IS("dfn") || IS("var")) { p_ital += closing ? (p_ital > 0 ? -1 : 0) : 1; return; }
    if (IS("code") || IS("kbd") || IS("samp") || IS("tt")) { p_code += closing ? (p_code > 0 ? -1 : 0) : 1; return; }
    if (IS("u") || IS("ins")) { p_ul += closing ? (p_ul > 0 ? -1 : 0) : 1; return; }
    if ((IS("video") || IS("audio")) && !closing) {
        int audio = IS("audio");
        char src[2200] = "", ab[2300], tmpv[40];
        attr_get(tag, tl, "src", src, sizeof src);
        int controls = attr_get(tag, tl, "controls", tmpv, sizeof tmpv) || attr_get(tag, tl, "rybik-autoplay", tmpv, sizeof tmpv);
        if (src[0]) url_join(bbase, src, ab, sizeof ab); else ab[0] = 0;
        int vi = (!audio || controls) ? bvid_add(ab, audio) : -1;
        if (vi >= 0) {
            struct bvid *vv = &bvids[vi];
            if (attr_get(tag, tl, "width", tmpv, sizeof tmpv) && !strchr(tmpv, '%')) vv->aw = clampi(atoi(tmpv), 0, 4000);
            if (attr_get(tag, tl, "height", tmpv, sizeof tmpv) && !strchr(tmpv, '%')) vv->ah = clampi(atoi(tmpv), 0, 4000);
            vv->loop = attr_get(tag, tl, "loop", tmpv, sizeof tmpv);
            vv->wide = attr_get(tag, tl, "rybik-wide", tmpv, sizeof tmpv);
            vv->autoplay = attr_get(tag, tl, "rybik-autoplay", tmpv, sizeof tmpv);
            if (!audio && attr_get(tag, tl, "poster", src, sizeof src) && src[0]) {
                url_join(bbase, src, ab, sizeof ab);
                vv->poster = bimg_add(ab);
            }
            block_break(1);
            struct bitem *it = add_item(IT_VIDEO);
            if (it) { it->s = vi; it->flags = 0; }
            block_break(1);
            bimg_pump();
        }
        p_invid = vi >= 0 ? vi : 0x7fff;
        return;
    }
    if ((IS("video") || IS("audio")) && closing) { p_invid = -1; return; }
    if (IS("source") && !closing) {
        char src[2200], ab[2300];
        if (p_invid >= 0 && p_invid < nbvids && !bvids[p_invid].url[0] && attr_get(tag, tl, "src", src, sizeof src) && src[0]) {
            url_join(bbase, src, ab, sizeof ab);
            snprintf(bvids[p_invid].url, sizeof bvids[p_invid].url, "%s", ab);
        }
        return;
    }
    if (IS("img") && !closing) {
        char src[2300], alt[300], dim[24];
        attr_get(tag, tl, "alt", alt, sizeof alt);
        if (!attr_get(tag, tl, "data-src", src, sizeof src) || !src[0])
            attr_get(tag, tl, "src", src, sizeof src);
        if (!src[0] && attr_get(tag, tl, "srcset", src, sizeof src)) {   /* "url 1x, url2 2x": take the first address */
            char *sp = strpbrk(src, " ,");
            if (sp) *sp = 0;
        }
        int bi = -1;
        if (src[0]) {
            char ab[2300];
            url_join(bbase, src, ab, sizeof ab);
            bi = bimg_add(ab);
        }
        if (bi >= 0) {
            struct bitem *it = add_item(IT_IMG);
            if (it) {
                it->s = bi;
                if (attr_get(tag, tl, "width", dim, sizeof dim) && !strchr(dim, '%')) it->aw = (short)clampi(atoi(dim), 0, 8000);
                if (attr_get(tag, tl, "height", dim, sizeof dim) && !strchr(dim, '%')) it->ah = (short)clampi(atoi(dim), 0, 8000);
                int off;
                char al2[300];
                utf8_ascii(alt, al2, sizeof al2);
                arena_add(al2, (int)strlen(al2), &off);
                it->alt = off;
                it->len = (int)strlen(al2);
                it->link = p_link;
                it->flags = (unsigned char)(p_psp ? BF_SP : 0);
                p_psp = 0;
                bimg_pump();
                return;
            }
        }
        if (alt[0] || p_link >= 0) {
            char lab[360];
            snprintf(lab, sizeof lab, "[%.200s]", alt[0] ? alt : "image");
            uint32_t save = p_hcol; int sh = p_hstyle;
            p_hstyle = 1; p_hcol = p_link >= 0 ? LINKCOL : C_DIM;
            emit_word(lab, (int)strlen(lab), 0);
            p_hstyle = sh; p_hcol = save;
        }
        return;
    }
    if ((IS("input") || IS("textarea") || IS("button")) && !closing) {
        char type[32], name[80], val[220], sz[16], chk[8];
        attr_get(tag, tl, "type", type, sizeof type);
        attr_get(tag, tl, "name", name, sizeof name);
        attr_get(tag, tl, "value", val, sizeof val);
        attr_get(tag, tl, "size", sz, sizeof sz);
        int checked = attr_get(tag, tl, "checked", chk, sizeof chk);
        for (char *c = type; *c; c++) *c = (char)tolower((unsigned char)*c);
        int kind = IK_TEXT;
        if (IS("button") || !strcmp(type, "submit") || !strcmp(type, "button") || !strcmp(type, "image") || !strcmp(type, "reset")) kind = IK_SUBMIT;
        else if (!strcmp(type, "hidden")) kind = IK_HIDDEN;
        else if (!strcmp(type, "checkbox") || !strcmp(type, "radio")) kind = IK_CHECK;
        else if (!strcmp(type, "password")) kind = IK_PASSWORD;
        if (IS("button") && !val[0]) snprintf(val, sizeof val, "OK");
        if (kind == IK_SUBMIT && !val[0]) snprintf(val, sizeof val, "%s", !strcmp(type, "reset") ? "Reset" : "Submit");
        int size = atoi(sz) > 0 ? imin(atoi(sz), 60) : 24;
        if (IS("textarea")) size = 40;
        int idx = new_input(name, val, kind, size, checked);
        if (idx >= 0 && kind != IK_HIDDEN) {
            struct bitem *it = add_item(IT_INPUT);
            if (it) {
                it->s = idx;
                it->kind = (unsigned char)kind;
                it->flags = (unsigned char)(p_psp ? BF_SP : 0);
                p_psp = 0;
            }
        }
        return;
    }
#undef IS
}

/* ---- whole-document parse */
static void raw_text_until(const char *h, size_t n, size_t *pos, const char *endtag)
{
    size_t el = strlen(endtag);
    for (size_t i = *pos; i + el + 2 <= n; i++)
        if (h[i] == '<' && h[i + 1] == '/' && !strncasecmp(h + i + 2, endtag, el)) {
            *pos = i;
            return;
        }
    *pos = n;
}

static void parse_html(const char *h, size_t n)
{
    size_t i = 0;
    while (i < n && nbit < BR_MAXITEMS) {
        if (h[i] != '<') {
            size_t s = i;
            while (i < n && h[i] != '<') i++;
            if (!p_skip[0])
                text_chunk(h + s, (int)(i - s));
            continue;
        }
        if (i + 3 < n && !strncmp(h + i, "<!--", 4)) {
            const char *e = memmem(h + i + 4, n - i - 4, "-->", 3);
            i = e ? (size_t)(e - h) + 3 : n;
            continue;
        }
        if (i + 1 < n && (h[i + 1] == '!' || h[i + 1] == '?')) {
            while (i < n && h[i] != '>') i++;
            i++;
            continue;
        }
        size_t s = i + 1;
        int closing = 0;
        if (s < n && h[s] == '/') { closing = 1; s++; }
        if (s >= n || !isalpha((unsigned char)h[s])) {   /* a lone '<' in the text */
            if (!p_skip[0]) text_chunk("<", 1);
            i++;
            continue;
        }
        size_t e = s;
        char q = 0;
        while (e < n && (q || h[e] != '>')) {
            if (q) { if (h[e] == q) q = 0; }
            else if (h[e] == '"' || h[e] == '\'') q = h[e];
            e++;
        }
        char nm[24];
        int nl = 0;
        size_t t = s;
        while (t < e && nl < 20 && (isalnum((unsigned char)h[t]) || h[t] == '-' || h[t] == ':')) nm[nl++] = (char)tolower((unsigned char)h[t++]);
        nm[nl] = 0;
        do_tag(h + s, (int)(e - s), nm, closing);
        i = e < n ? e + 1 : n;
        if (!closing && !p_skip[0] && (!strcmp(nm, "textarea"))) {   /* its content is the initial value */
            size_t b = i;
            raw_text_until(h, n, &i, "textarea");
            if (nbinps > 0 && binps[nbinps - 1].kind == IK_TEXT) {
                char *d = malloc(i - b + 8);
                if (d) {
                    int dl = decode_entities(h + b, (int)(i - b), d);
                    d[dl] = 0;
                    snprintf(binps[nbinps - 1].val, sizeof binps[0].val, "%.199s", d);
                    binps[nbinps - 1].vlen = (int)strlen(binps[nbinps - 1].val);
                    free(d);
                }
            }
        } else if (!closing && p_skip[0] && (!strcmp(p_skip, "script") || !strcmp(p_skip, "style")) && !strcmp(nm, p_skip)) {
            raw_text_until(h, n, &i, p_skip);   /* skip the program text without looking inside */
        }
    }
}

/* text in a legacy 8-bit encoding -> UTF-8 (only what matters for Western/Central European pages) */
static char *to_utf8(const unsigned char *in, size_t n, const char *charset, size_t *outn)
{
    char *o = malloc(n * 3 + 4);
    if (!o)
        return NULL;
    int l2 = !strcasecmp(charset, "iso-8859-2") || !strcasecmp(charset, "latin2");
    int w1250 = !strcasecmp(charset, "windows-1250") || !strcasecmp(charset, "cp1250");
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned b = in[i], cp = b;
        if (b >= 0x80) {
            static const unsigned pl_l2[][2] = {{0xA1, 0x104}, {0xA3, 0x141}, {0xA6, 0x15A}, {0xAC, 0x179}, {0xAF, 0x17B}, {0xB1, 0x105}, {0xB3, 0x142}, {0xB6, 0x15B},
                {0xBC, 0x17A}, {0xBF, 0x17C}, {0xC6, 0x106}, {0xCA, 0x118}, {0xD1, 0x143}, {0xE6, 0x107}, {0xEA, 0x119}, {0xF1, 0x144}, {0, 0}};
            static const unsigned pl_1250[][2] = {{0xA5, 0x104}, {0xB9, 0x105}, {0x8C, 0x15A}, {0x9C, 0x15B}, {0x8F, 0x179}, {0x9F, 0x17A}, {0xA3, 0x141}, {0xB3, 0x142},
                {0xAF, 0x17B}, {0xBF, 0x17C}, {0xC6, 0x106}, {0xE6, 0x107}, {0xCA, 0x118}, {0xEA, 0x119}, {0xD1, 0x143}, {0xF1, 0x144}, {0, 0}};
            const unsigned (*tb)[2] = l2 ? pl_l2 : w1250 ? pl_1250 : NULL;
            for (int j = 0; tb && tb[j][0]; j++)
                if (tb[j][0] == b) cp = tb[j][1];
            if (!tb && b >= 0x80 && b < 0xA0) {   /* windows-1252 punctuation */
                static const unsigned w1252[32] = {0x20AC, 0x20, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x20, 0x17D, 0x20,
                                                   0x20, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x20, 0x17E, 0x178};
                cp = w1252[b - 0x80];
            }
        }
        k += (size_t)put_utf8(o + k, (int)cp);
    }
    o[k] = 0;
    *outn = k;
    return o;
}

static void parse_document(const char *body, size_t n, const char *charset_hdr, int is_plain)
{
    doc_clear();
    char charset[40] = "";
    snprintf(charset, sizeof charset, "%s", charset_hdr);
    if (!charset[0]) {   /* <meta charset=...> in the first 2 KB */
        size_t m = n < 2048 ? n : 2048;
        char head[2049];
        memcpy(head, body, m);
        head[m] = 0;
        for (size_t i = 0; i < m; i++) head[i] = (char)tolower((unsigned char)head[i]);
        char *c = strstr(head, "charset=");
        if (c) {
            c += 8;
            if (*c == '"' || *c == '\'') c++;
            size_t k = 0;
            while (c[k] && (isalnum((unsigned char)c[k]) || c[k] == '-' || c[k] == '_') && k + 1 < sizeof charset) { charset[k] = c[k]; k++; }
            charset[k] = 0;
        }
    }
    int legacy = charset[0] && strcasecmp(charset, "utf-8") && strcasecmp(charset, "utf8") && strcasecmp(charset, "us-ascii");
    size_t un = n;
    char *conv = NULL;
    const char *src = body;
    if (legacy) {
        conv = to_utf8((const unsigned char *)body, n, charset, &un);
        if (conv) src = conv;
        else un = n;
    }
    if (is_plain) {
        p_pre = 1;
        p_code = 0;
        text_chunk(src, (int)un);
    } else
        parse_html(src, un);
    free(conv);
    p_pre = 0;
}

/* ================================================================== layout */
#define BR_LM (8 * S)
#define BR_IND (3 * CW)

static int item_w(const struct bitem *it)
{
    switch (it->type) {
    case IT_WORD: case IT_BULLET: return it->len * CW * it->scale;
    case IT_INPUT: {
        struct binput *b = &binps[it->s];
        if (it->kind == IK_SUBMIT) return ((int)strlen(b->val) + 2) * CW;
        if (it->kind == IK_CHECK) return 3 * CW;
        return b->size * CW + 8 * S;
    }
    }
    return 0;
}

static int item_h(const struct bitem *it)
{
    if (it->type == IT_INPUT)
        return CH + 4 * S;
    return CH * it->scale;
}

static void do_layout(int width)
{
    blayout_w = width;
    int y = 0, x = 0, line_h = 0, has = 0, gap = 0, right = width - 6 * S;
    for (int i = 0; i < nbit; i++) {
        struct bitem *it = &bit[i];
        int lft = BR_LM + it->ind * BR_IND;
        it->y = y;
        switch (it->type) {
        case IT_BREAK:
            if (has) { y += line_h; has = 0; line_h = 0; }
            if (y > 0 && it->brk * (CH / 2) > gap) gap = it->brk * (CH / 2);
            it->y = y;
            break;
        case IT_NL:
            if (has) { y += line_h; has = 0; line_h = 0; }
            else y += CH;
            it->y = y;
            break;
        case IT_HR:
            if (has) { y += line_h; has = 0; line_h = 0; }
            y += gap; gap = 0;
            it->y = y + CH / 2;
            it->x = BR_LM;
            it->w = width - BR_LM - 6 * S;
            it->h = S;
            y += CH;
            break;
        case IT_VIDEO: {
            struct bvid *vv = &bvids[it->s];
            if (has) { y += line_h; has = 0; line_h = 0; }
            y += gap; gap = 0;
            int avail = imax(160, right - lft), aw_, ah_;
            vid_area(vv, avail, &aw_, &ah_);
            it->x = lft;
            it->y = y;
            it->w = vv->audio ? imin(avail, imax(320, 44 * CW)) : aw_;
            it->h = ah_ + BTNH;
            y += it->h;
            line_h = 0;
            break;
        }
        default: {
            int w, h;
            if (it->type == IT_IMG) {
                img_item_size(it, imax(16, right - lft), &w, &h);
                struct bimg *bi = it->s >= 0 && it->s < nbimgs ? &bimgs[it->s] : NULL;
                if (bi && bi->state == BI_FAIL && w == 0) {      /* failed: show the alt text as a label */
                    if (it->len > 0 || it->link >= 0) { w = (imin(it->len > 0 ? it->len : 5, 60) + 2) * CW; h = CH; }
                }
            } else {
                w = item_w(it);
                h = item_h(it);
            }
            int sp = (it->flags & BF_SP) ? CW : 0, gp = (it->flags & BF_GAP) ? 2 * CW : 0;
            if (has && x + sp + gp + w > right) {
                y += line_h; has = 0; line_h = 0;
            }
            if (!has) {
                y += gap; gap = 0;
                x = lft;
                sp = gp = 0;
                it->y = y;
            }
            if (it->type == IT_BULLET) {
                it->x = imax(2 * S, lft - w - CW);
                it->w = w; it->h = h;
                has = 1;
                line_h = imax(line_h, h);
                if (x < lft) x = lft;
                break;
            }
            it->x = x + sp + gp;
            it->w = w; it->h = h;
            x = it->x + w;
            has = 1;
            line_h = imax(line_h, h);
        }
        }
    }
    if (has) y += line_h;
    bdoc_h = y + 2 * CH;
}

/* first item whose bottom edge is at or below y (items are in non-decreasing y order) */
static int first_visible(int y)
{
    int lo = 0, hi = nbit;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (bit[mid].y + bit[mid].h + CH < y) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* lay the page out again (a picture got its size) without moving what the reader is looking at */
static void relayout_keep(void)
{
    if (nbit == 0 || blayout_w <= 0)
        return;
    int a = first_visible(bscroll);
    if (a >= nbit) a = nbit - 1;
    int off = bscroll - bit[a].y;
    do_layout(blayout_w);
    bscroll = bit[a].y + off;
    if (bscroll < 0) bscroll = 0;
    damage_win(APP_BROWSER);
}

/* ================================================================== loading pages */
#define BR_MAXHIST 60
struct hist { char url[2200]; int scroll; };
static struct hist bhist[BR_MAXHIST];
static int nhist, hpos = -1;
static char burl[2200];                  /* address bar text */
static int burl_len, burl_fresh;
static char bcur_url[2200];              /* URL of the page shown */
static char bstatus[300];
static int bload_state;                  /* 0 idle, 1 loading */
static pid_t rf_pid;
static int rf_fd = -1;
static char *rx;
static size_t rxlen, rxcap, rx_scan, rx_body;
static int rx_hdr_done, rx_status;
static char rx_url[2100], rx_type[200], rx_err[400], rx_msg[200];
static char *last_body;                  /* the raw bytes of the page shown (for saving) */
static size_t last_body_len;
static char last_type[200];
static int pending_scroll;
enum { BS_BACK = 1, BS_FWD, BS_RELOAD, BS_URL, BS_GO, BS_HOME, BS_SCROLL, BS_PAGE, BS_LINK = 1000, BS_INP = 40000 };

static void br_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void br_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(bstatus, sizeof bstatus, fmt, ap);
    va_end(ap);
}

static const char *browser_home_html =
    "<html><head><title>Start page</title></head><body>"
    "<h1>rybikOS browser</h1>"
    "<p>Type a web address or some search words in the bar above (Ctrl+L), then press Enter.</p>"
    "<form action=\"https://html.duckduckgo.com/html/\" method=\"get\"><b>Search the web:</b> "
    "<input name=\"q\" size=\"34\"> <input type=\"submit\" value=\"Search\"></form>"
    "<h2>Some pages that work well here</h2>"
    "<ul>"
    "<li><a href=\"https://en.wikipedia.org/wiki/Main_Page\">Wikipedia (English)</a></li>"
    "<li><a href=\"https://pl.wikipedia.org/wiki/Strona_g%C5%82%C3%B3wna\">Wikipedia (polski)</a></li>"
    "<li><a href=\"https://news.ycombinator.com/\">Hacker News</a></li>"
    "<li><a href=\"https://text.npr.org/\">NPR (text edition)</a></li>"
    "<li><a href=\"https://lite.cnn.com/\">CNN Lite</a></li>"
    "<li><a href=\"https://example.com/\">example.com</a></li>"
    "</ul>"
    "<h2>Keys</h2>"
    "<ul><li>Tab / Shift+Tab: jump between links and fields, Enter: open or press</li>"
    "<li>Up/Down, PgUp/PgDn, Space, Home/End or mouse wheel: scroll</li>"
    "<li>Alt+Left / Alt+Right or Backspace: back / forward &nbsp; F5: reload &nbsp; Esc: stop</li>"
    "<li>Ctrl+S: save the page or file to your Downloads folder</li></ul>"
    "<p>This browser shows text, links and simple forms. It has no pictures, JavaScript or styling, "
    "so complicated sites may look plain or not work. "
    "Your own pages work too: write an .html file with Code, then open <b>file:///data/home/yourpage.html</b></p>"
    "</body></html>";

static void show_html_string(const char *html, const char *url)
{
    snprintf(bbase, sizeof bbase, "%s", url);
    parse_document(html, strlen(html), "utf-8", 0);
    snprintf(bcur_url, sizeof bcur_url, "%s", url);
    do_layout(blayout_w > 0 ? blayout_w : 600);
    damage_win(APP_BROWSER);
}

static void html_escape_into(const char *in, char *out, size_t on)
{
    size_t o = 0;
    for (; *in && o + 7 < on; in++) {
        if (*in == '<') { memcpy(out + o, "&lt;", 4); o += 4; }
        else if (*in == '>') { memcpy(out + o, "&gt;", 4); o += 4; }
        else if (*in == '&') { memcpy(out + o, "&amp;", 5); o += 5; }
        else out[o++] = *in;
    }
    out[o] = 0;
}

static void show_message_page(const char *heading, const char *msg, const char *url)
{
    char m[1200], u[800], html[2400];
    html_escape_into(msg, m, sizeof m);
    html_escape_into(url, u, sizeof u);
    snprintf(html, sizeof html, "<h1>%.100s</h1><p>%s</p><p>Address: %s</p><p><a href=\"about:home\">Start page</a></p>", heading, m, u);
    show_html_string(html, url);
}

/* ---- pages that are just a picture, a video or a sound ---- */
static int type_is_media(const char *t)
{
    return !strncasecmp(t, "video/", 6) || !strncasecmp(t, "audio/", 6) || strcasestr(t, "mpegurl") ||
           !strncasecmp(t, "application/ogg", 15) || !strncasecmp(t, "application/x-mpegurl", 21) || !strncasecmp(t, "application/dash", 16);
}

static int type_is_image(const char *t)
{
    return !strncasecmp(t, "image/", 6) && !strcasestr(t, "svg") && !strcasestr(t, "icon");
}

static int path_is_media(const char *u, int *audio)
{
    static const char *vid[] = {".mp4", ".m4v", ".webm", ".mkv", ".mov", ".avi", ".flv", ".ts", ".m3u8", ".ogv", ".3gp", NULL};
    static const char *aud[] = {".mp3", ".ogg", ".oga", ".opus", ".flac", ".wav", ".m4a", ".aac", ".wma", NULL};
    char p[2200];
    snprintf(p, sizeof p, "%s", u);
    char *q = strpbrk(p, "?#");
    if (q) *q = 0;
    for (int i = 0; vid[i]; i++) if (ends_with(p, vid[i])) { *audio = 0; return 1; }
    for (int i = 0; aud[i]; i++) if (ends_with(p, aud[i])) { *audio = 1; return 1; }
    return 0;
}

static void show_media_page(const char *url, int audio)
{
    char ue[2400], html[3000];
    size_t o = 0;
    for (const char *c = url; *c && o + 8 < sizeof ue; c++) {
        if (*c == '"') { memcpy(ue + o, "&quot;", 6); o += 6; }
        else if (*c == '&') { memcpy(ue + o, "&amp;", 5); o += 5; }
        else if (*c == '<' || *c == '>') { ue[o++] = '%'; ue[o++] = *c == '<' ? '3' : '3'; ue[o++] = *c == '<' ? 'C' : 'E'; }
        else ue[o++] = *c;
    }
    ue[o] = 0;
    if (audio)
        snprintf(html, sizeof html, "<h1>Sound</h1><audio src=\"%s\" rybik-autoplay controls></audio><p>%s</p>", ue, ue);
    else
        snprintf(html, sizeof html, "<video src=\"%s\" rybik-wide rybik-autoplay controls></video>", ue);
    show_html_string(html, url);
    snprintf(bcur_url, sizeof bcur_url, "%s", url);
    snprintf(burl, sizeof burl, "%s", url);
    burl_len = (int)strlen(burl);
    if (hpos >= 0 && hpos < nhist)
        snprintf(bhist[hpos].url, sizeof bhist[hpos].url, "%s", url);
}

static void show_image_page(const char *url, const uint8_t *data, size_t n)
{
    char ue[2400], html[3000];
    size_t o = 0;
    for (const char *c = url; *c && o + 8 < sizeof ue; c++) {
        if (*c == '"') { memcpy(ue + o, "&quot;", 6); o += 6; }
        else if (*c == '&') { memcpy(ue + o, "&amp;", 5); o += 5; }
        else ue[o++] = *c;
    }
    ue[o] = 0;
    snprintf(html, sizeof html, "<img src=\"%s\">", ue);
    bimg_hold = 1;
    show_html_string(html, url);
    bimg_supply(url, data, n);
    bimg_hold = 0;
    bimg_pump();
}

static void rf_reset(void)
{
    if (rf_fd >= 0) { ext_del(rf_fd); close(rf_fd); rf_fd = -1; }
    if (rf_pid > 0) {
        kill(rf_pid, SIGKILL);
        int st;
        waitpid(rf_pid, &st, 0);
        rf_pid = 0;
    }
    free(rx);
    rx = NULL;
    rxlen = rxcap = rx_scan = rx_body = 0;
    rx_hdr_done = 0;
    rx_status = 0;
    rx_url[0] = rx_type[0] = rx_err[0] = rx_msg[0] = 0;
    bload_state = 0;
}

static void br_save(void);

static void rf_finish(void)
{
    int st = 0;
    if (rf_pid > 0) { waitpid(rf_pid, &st, 0); rf_pid = 0; }
    if (rf_fd >= 0) { ext_del(rf_fd); close(rf_fd); rf_fd = -1; }
    bload_state = 0;
    const char *url = rx_url[0] ? rx_url : bcur_url;
    if (rx_err[0] || !rx_hdr_done) {
        const char *m = rx_err[0] ? rx_err : "The helper program stopped without an answer.";
        if (!access("/bin/rfetch", X_OK) == 0 && !getenv("RGUI_RFETCH") && !rx_err[0])
            m = "The network helper (rfetch) is not part of this build.";
        show_message_page("Cannot load this page", m, bcur_url);
        br_status("Failed: %.200s", m);
        free(rx); rx = NULL; rxlen = rxcap = 0;
        return;
    }
    const char *body = rx + rx_body;
    size_t bl = rxlen - rx_body;
    free(last_body);
    last_body = malloc(bl + 1);
    if (last_body) { memcpy(last_body, body, bl); last_body[bl] = 0; last_body_len = bl; }
    snprintf(last_type, sizeof last_type, "%s", rx_type);
    char type[200], charset[40] = "";
    snprintf(type, sizeof type, "%s", rx_type);
    for (char *c = type; *c; c++) *c = (char)tolower((unsigned char)*c);
    char *cs = strstr(type, "charset=");
    if (cs) {
        cs += 8;
        if (*cs == '"') cs++;
        size_t k = 0;
        while (cs[k] && (isalnum((unsigned char)cs[k]) || cs[k] == '-' || cs[k] == '_') && k + 1 < sizeof charset) { charset[k] = cs[k]; k++; }
        charset[k] = 0;
    }
    int is_html = !type[0] ? (bl > 0 && memchr(body, '<', bl < 200 ? bl : 200) != NULL) : (strstr(type, "html") != NULL);
    int is_text = strstr(type, "text/") == type || strstr(type, "json") || strstr(type, "xml") || strstr(type, "javascript");
    snprintf(bcur_url, sizeof bcur_url, "%s", url);
    snprintf(burl, sizeof burl, "%s", url);
    burl_len = (int)strlen(burl);
    if (hpos >= 0 && hpos < nhist)
        snprintf(bhist[hpos].url, sizeof bhist[hpos].url, "%s", url);
    if (rx_status >= 400 && !is_html && !is_text) {
        char m[200];
        snprintf(m, sizeof m, "The server answered with error %d.", rx_status);
        show_message_page("Cannot load this page", m, url);
    } else if (type_is_image(type) && bl > 0) {
        char u2[2200];
        snprintf(u2, sizeof u2, "%s", url);
        show_image_page(u2, (const uint8_t *)body, bl);
    } else if (is_html || is_text) {
        snprintf(bbase, sizeof bbase, "%s", url);
        parse_document(body, bl, charset, !is_html);
        do_layout(blayout_w > 0 ? blayout_w : 600);
        if (rx_status >= 400 && nbit == 0)
            show_message_page("Page not available", "The server sent an error and no content.", url);
    } else {
        char m[400];
        snprintf(m, sizeof m, "This file is of type %.100s (%zu bytes) and cannot be shown here. Press Ctrl+S to save it to your Downloads folder.", rx_type, bl);
        show_message_page("Cannot show this file type", m, url);
    }
    bscroll = pending_scroll;
    pending_scroll = 0;
    if (rx_status >= 400)
        br_status("Done (server status %d)", rx_status);
    else
        br_status("Done: %zu bytes", bl);
    free(rx); rx = NULL; rxlen = rxcap = 0;
    damage_win(APP_BROWSER);
}

static void rf_parse_headers(void)
{
    while (!rx_hdr_done && rx_scan < rxlen) {
        char *nlp = memchr(rx + rx_scan, '\n', rxlen - rx_scan);
        if (!nlp)
            return;
        *nlp = 0;
        char *l = rx + rx_scan;
        rx_scan = (size_t)(nlp - rx) + 1;
        if (!strncmp(l, "@end", 4)) { rx_hdr_done = 1; rx_body = rx_scan; }
        else if (!strncmp(l, "@status ", 8)) rx_status = atoi(l + 8);
        else if (!strncmp(l, "@url ", 5)) snprintf(rx_url, sizeof rx_url, "%s", l + 5);
        else if (!strncmp(l, "@type ", 6)) snprintf(rx_type, sizeof rx_type, "%s", l + 6);
        else if (!strncmp(l, "@error ", 7)) snprintf(rx_err, sizeof rx_err, "%s", l + 7);
        else if (!strncmp(l, "@msg ", 5)) { snprintf(rx_msg, sizeof rx_msg, "%s", l + 5); br_status("%.250s", rx_msg); damage_win(APP_BROWSER); }
    }
}

static void rf_data(int fd)
{
    char tmp[16384];
    ssize_t r = read(fd, tmp, sizeof tmp);
    if (r > 0) {
        if (rxlen + (size_t)r > (size_t)BR_MAXBODY) {
            rf_finish();
            return;
        }
        size_t cap = rxcap;
        char *n = grow(rx, &cap, rxlen + (size_t)r + 1, 1);
        if (!n) { rf_finish(); return; }
        rx = n; rxcap = cap;
        memcpy(rx + rxlen, tmp, (size_t)r);
        rxlen += (size_t)r;
        rf_parse_headers();
        if (rx_hdr_done && rx_status < 400 && type_is_media(rx_type)) {
            /* a video or a sound: stop downloading, the player streams it itself */
            char u[2200];
            snprintf(u, sizeof u, "%s", rx_url[0] ? rx_url : bcur_url);
            int au = !strncasecmp(rx_type, "audio/", 6);
            int sv = rf_pid > 0;
            (void)sv;
            rf_reset();
            show_media_page(u, au);
            bscroll = 0;
            br_status("Media: %.200s", u);
            damage_win(APP_BROWSER);
            return;
        }
        if (rx_hdr_done)
            br_status("Loading ... %zu KB", (rxlen - rx_body) / 1024);
        damage_win(APP_BROWSER);
        return;
    }
    if (r < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    rf_finish();
}

static void rf_start(const char *url)
{
    rf_reset();
    const char *bin = "/bin/rfetch";
#ifdef RGUI_TEST
    if (getenv("RGUI_RFETCH")) bin = getenv("RGUI_RFETCH");
#endif
    int po[2];
    if (access(bin, X_OK) != 0 || pipe(po) < 0) {
        show_message_page("Cannot load this page", "The network helper (rfetch) is not part of this build. Rebuild with ./build.sh deps and ./build.sh all.", url);
        br_status("rfetch is missing");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) { close(po[0]); close(po[1]); br_status("fork failed"); return; }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 2); }
        dup2(po[1], 1);
        close(po[0]); close(po[1]);
        execl(bin, "rfetch", url, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(po[1]);
    fcntl(po[0], F_SETFL, O_NONBLOCK);
    fcntl(po[0], F_SETFD, FD_CLOEXEC);
    rf_pid = pid;
    rf_fd = po[0];
    ext_add(rf_fd, rf_data);
    bload_state = 1;
    snprintf(bcur_url, sizeof bcur_url, "%s", url);
    br_status("Loading %.250s ...", url);
    damage_win(APP_BROWSER);
}

static void url_encode_into(const char *in, char *out, size_t on)
{
    size_t o = 0;
    for (; *in && o + 4 < on; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else if (c == ' ') out[o++] = '+';
        else o += (size_t)snprintf(out + o, on - o, "%%%02X", c);
    }
    out[o] = 0;
}

static void load_local_file(const char *path)
{
    snprintf(bcur_url, sizeof bcur_url, "file://%s", path);
    snprintf(burl, sizeof burl, "%s", bcur_url);
    burl_len = (int)strlen(burl);
    struct stat st;
    int is_au = 0;
    if (path_is_media(path, &is_au)) {
        show_media_page(bcur_url, is_au);
        br_status("Opened %s", path);
        bscroll = 0;
        return;
    }
    if (ends_with(path, ".png") || ends_with(path, ".jpg") || ends_with(path, ".jpeg") || ends_with(path, ".gif") || ends_with(path, ".bmp") ||
        ends_with(path, ".PNG") || ends_with(path, ".JPG") || ends_with(path, ".JPEG") || ends_with(path, ".GIF") || ends_with(path, ".BMP") ||
        ends_with(path, ".webp") || ends_with(path, ".WEBP")) {
        bimg_hold = 0;
        char html[2600];
        snprintf(html, sizeof html, "<img src=\"%.2000s\">", bcur_url);
        show_html_string(html, bcur_url);
        br_status("Opened %s", path);
        bscroll = 0;
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (fd >= 0) close(fd);
        show_message_page("Cannot open this file", strerror(errno ? errno : ENOENT), bcur_url);
        return;
    }
    size_t cap = (size_t)(st.st_size < BR_MAXBODY ? st.st_size : BR_MAXBODY);
    char *buf = malloc(cap + 1);
    if (!buf) { close(fd); return; }
    ssize_t r = read(fd, buf, cap);
    close(fd);
    if (r < 0) r = 0;
    buf[r] = 0;
    int html = ends_with(path, ".html") || ends_with(path, ".htm") || ends_with(path, ".xhtml");
    snprintf(bbase, sizeof bbase, "%s", bcur_url);
    parse_document(buf, (size_t)r, "", !html);
    do_layout(blayout_w > 0 ? blayout_w : 600);
    free(last_body);
    last_body = buf;
    last_body_len = (size_t)r;
    snprintf(last_type, sizeof last_type, "%s", html ? "text/html" : "text/plain");
    br_status("Opened %s", path);
    bscroll = pending_scroll;
    pending_scroll = 0;
    damage_win(APP_BROWSER);
}

/* Starts loading what was typed: a web address, search words, a file path, or about:home */
static void br_go(const char *raw, int push)
{
    char in[2200];
    snprintf(in, sizeof in, "%s", raw);
    char *s = in;
    while (isspace((unsigned char)*s)) s++;
    for (size_t l = strlen(s); l > 0 && isspace((unsigned char)s[l - 1]); l--) s[l - 1] = 0;
    if (!*s)
        return;
    char target[2200];
    if (!strcmp(s, "about:home") || !strcmp(s, "about:")) {
        snprintf(target, sizeof target, "about:home");
    } else if (!strncasecmp(s, "file://", 7)) {
        snprintf(target, sizeof target, "%s", s);
    } else if (s[0] == '/') {
        snprintf(target, sizeof target, "file://%s", s);
    } else if (!strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8)) {
        snprintf(target, sizeof target, "%s", s);
    } else if (url_has_scheme(s) && strncasecmp(s, "localhost", 9) != 0 && !strchr(s, ' ') && !isdigit((unsigned char)s[0]) && strchr(s, ':') < strchr(s, '.')) {
        snprintf(target, sizeof target, "%s", s);   /* some other scheme: rfetch will say it is unsupported */
    } else if (!strchr(s, ' ') && (isdigit((unsigned char)s[0]) || !strncasecmp(s, "localhost", 9))) {
        snprintf(target, sizeof target, "http://%s", s);   /* addresses like 192.168.1.1 or localhost:8000 have no HTTPS */
    } else if (!strchr(s, ' ') && strchr(s, '.')) {
        snprintf(target, sizeof target, "https://%s", s);
    } else {
        char q[1000];
        url_encode_into(s, q, sizeof q);
        snprintf(target, sizeof target, "https://html.duckduckgo.com/html/?q=%s", q);
    }
    if (push) {   /* history: remember where we were, add the new address after it */
        if (hpos >= 0 && hpos < nhist)
            bhist[hpos].scroll = bscroll;
        nhist = hpos + 1;
        if (nhist >= BR_MAXHIST) {
            memmove(bhist, bhist + 1, sizeof bhist[0] * (BR_MAXHIST - 1));
            nhist = BR_MAXHIST - 1;
        }
        snprintf(bhist[nhist].url, sizeof bhist[nhist].url, "%s", target);
        bhist[nhist].scroll = 0;
        hpos = nhist++;
    }
    bfocus = 0;
    bfocus_item = -1;
    if (!strcmp(target, "about:home")) {
        rf_reset();
        show_html_string(browser_home_html, "about:home");
        snprintf(burl, sizeof burl, "about:home");
        burl_len = (int)strlen(burl);
        br_status("Start page");
        bscroll = pending_scroll;
        pending_scroll = 0;
    } else if (!strncmp(target, "file://", 7)) {
        rf_reset();
        load_local_file(target + 7);
    } else {
        snprintf(burl, sizeof burl, "%s", target);
        burl_len = (int)strlen(burl);
        rf_start(target);
    }
    damage_win(APP_BROWSER);
}

static void br_back(void)
{
    if (hpos <= 0)
        return;
    bhist[hpos].scroll = bscroll;
    hpos--;
    pending_scroll = bhist[hpos].scroll;
    br_go(bhist[hpos].url, 0);
}

static void br_forward(void)
{
    if (hpos + 1 >= nhist)
        return;
    bhist[hpos].scroll = bscroll;
    hpos++;
    pending_scroll = bhist[hpos].scroll;
    br_go(bhist[hpos].url, 0);
}

static void br_reload(void)
{
    if (bload_state) {
        rf_reset();
        br_status("Stopped.");
        damage_win(APP_BROWSER);
        return;
    }
    if (hpos >= 0 && hpos < nhist) {
        pending_scroll = bscroll;
        br_go(bhist[hpos].url, 0);
    }
}

static void br_save(void)
{
    if (!last_body || !last_body_len) {
        br_status("Nothing to save.");
        return;
    }
    char dir[PATH_MAX], name[120] = "page.html", path[PATH_MAX + 140];
    snprintf(dir, sizeof dir, "%.400s/Downloads", home);
    mkdir(dir, 0755);
    const char *u = bcur_url;
    const char *q = strpbrk(u, "?#");
    size_t ul = q ? (size_t)(q - u) : strlen(u);
    const char *sl = u + ul;
    while (sl > u && sl[-1] != '/') sl--;
    if (u + ul > sl && !strstr(sl, "://")) {
        snprintf(name, sizeof name, "%.*s", (int)imin((int)(u + ul - sl), 100), sl);
        for (char *c = name; *c; c++) if (!isalnum((unsigned char)*c) && *c != '.' && *c != '-' && *c != '_') *c = '_';
    } else if (strstr(last_type, "html")) snprintf(name, sizeof name, "page.html");
    else snprintf(name, sizeof name, "download");
    if (!name[0] || name[0] == '.') snprintf(name, sizeof name, "download");
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { br_status("Cannot save: %s", strerror(errno)); return; }
    size_t off = 0;
    while (off < last_body_len) {
        ssize_t w = write(fd, last_body + off, last_body_len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    fsync(fd);
    close(fd);
    br_status("Saved to %s", path);
}

/* ================================================================== forms, focus */
static int form_submit(int f, int btn)
{
    if (f < 0 || f >= nbforms) {
        br_status("This field is not inside a form.");
        return 0;
    }
    if (bforms[f].post) {
        br_status("This form needs the POST method, which this browser does not support yet.");
        return 0;
    }
    char url[2400];
    char base[1200];
    url_join(bbase, bforms[f].action, base, sizeof base);
    char *hash = strchr(base, '#');
    if (hash) *hash = 0;
    size_t u = (size_t)snprintf(url, sizeof url, "%s%c", base, strchr(base, '?') ? '&' : '?');
    int first = 1;
    for (int i = 0; i < nbinps; i++) {
        struct binput *b = &binps[i];
        if (b->form != f || !b->name[0])
            continue;
        if (b->kind == IK_SUBMIT && i != btn) continue;
        if (b->kind == IK_CHECK && !b->checked) continue;
        char n[200], v[700];
        url_encode_into(b->name, n, sizeof n);
        url_encode_into(b->val, v, sizeof v);
        if (u + strlen(n) + strlen(v) + 4 >= sizeof url)
            break;
        u += (size_t)snprintf(url + u, sizeof url - u, "%s%s=%s", first ? "" : "&", n, v);
        first = 0;
    }
    br_go(url, 1);
    return 1;
}

static int focusable(int j)
{
    const struct bitem *it = &bit[j];
    if (it->type == IT_INPUT)
        return 1;
    return it->type == IT_WORD && it->link >= 0 && (j == 0 || bit[j - 1].link != it->link);
}

static void scroll_to_item(int j, int ah)
{
    if (j < 0 || j >= nbit)
        return;
    if (bit[j].y < bscroll + CH)
        bscroll = imax(0, bit[j].y - 2 * CH);
    else if (bit[j].y + bit[j].h > bscroll + ah - CH)
        bscroll = imax(0, bit[j].y + bit[j].h - ah + 2 * CH);
}

static void focus_move(int dir)
{
    int j = bfocus_item;
    for (int n = 0; n < nbit; n++) {
        j += dir;
        if (j < 0 || j >= nbit) {   /* ran off the page: go to the address bar */
            bfocus_item = -1;
            bfocus = 1;
            burl_fresh = 1;
            damage_win(APP_BROWSER);
            return;
        }
        if (focusable(j)) {
            bfocus_item = j;
            bfocus = (bit[j].type == IT_INPUT && (bit[j].kind == IK_TEXT || bit[j].kind == IK_PASSWORD)) ? 2 : 0;
            scroll_to_item(j, bview_h);
            damage_win(APP_BROWSER);
            return;
        }
    }
}

static void activate_item(int j)
{
    if (j < 0 || j >= nbit)
        return;
    struct bitem *it = &bit[j];
    if (it->type == IT_WORD && it->link >= 0 && it->link < nblinks) {
        br_go(blinks[it->link], 1);
    } else if (it->type == IT_INPUT) {
        struct binput *b = &binps[it->s];
        if (it->kind == IK_SUBMIT) form_submit(b->form, it->s);
        else if (it->kind == IK_CHECK) { b->checked = !b->checked; }
        else { bfocus = 2; bfocus_item = j; }
    }
    damage_win(APP_BROWSER);
}

/* ================================================================== drawing */
static int sb_y, sb_h, sb_track_y, sb_track_h;

/* ---- video / audio box: picture (or poster, or black) with a control bar below */
static void vid_draw(int i, int sx, int sy, int w, int h)
{
    struct bvid *v = &bvids[i];
    int ph = h - BTNH;
    v->dx = sx; v->dy = sy; v->dw = w; v->dh = ph; v->cx = sx; v->cy = sy + ph; v->cw = w;
    int sub0 = BS_VID + i * 8;
    if (!v->audio) {
        int cur = i == cur_vid;
        int showing = cur && vframe && v->state != VS_IDLE && v->state != VS_ERROR;
        if (showing)
            blit_frame(sx, sy, w, ph, vframe, vfw, vfh);
        else {
            fill(sx, sy, w, ph, RGB(0, 0, 0));
            if (v->poster >= 0 && v->poster < nbimgs && bimgs[v->poster].state == BI_READY && bimgs[v->poster].px) {
                struct bimg *pb = &bimgs[v->poster];
                int pw = w, pheight = (int)((long)pb->h * w / pb->w);
                if (pheight > ph) { pheight = ph; pw = (int)((long)pb->w * ph / pb->h); }
                blit_img(sx + (w - pw) / 2, sy + (ph - pheight) / 2, pw, pheight, pb->px, pb->w, pb->h);
            }
        }
        int idle = v->state == VS_IDLE || v->state == VS_PAUSED || v->state == VS_ENDED;
        if (idle) {
            int sz = imax(10 * S, imin(w, ph) / 8), cx = sx + w / 2, cy = sy + ph / 2;
            for (int yy = -sz - 2 * S; yy <= sz + 2 * S; yy++)
                fill(cx - sz / 2 - 2 * S, cy + yy, imax(0, (sz + 2 * S - abs(yy)) * 3 / 2 + 2 * S), 1, RGB(0, 0, 0));
            for (int yy = -sz; yy <= sz; yy++)
                fill(cx - sz / 2, cy + yy, imax(0, (sz - abs(yy)) * 3 / 2), 1, RGB(255, 255, 255));
        } else if (v->state == VS_LOADING) {
            const char *m = v->err[0] ? v->err : "Loading ...";
            int tw = (int)strlen(m) * CW;
            fill(sx + (w - tw) / 2 - 4 * S, sy + ph / 2 - CH / 2 - 2 * S, tw + 8 * S, CH + 4 * S, RGB(0, 0, 0));
            text_fit(sx + (w - tw) / 2, sy + ph / 2 - CH / 2, w - 8 * S, m, C_TEXT);
        } else if (v->state == VS_ERROR) {
            text_fit(sx + 6 * S, sy + ph / 2 - CH / 2, w - 12 * S, v->err[0] ? v->err : "Cannot play this video.", C_WARN);
        }
        ahot_nh(sx, sy, w, ph, sub0);
    }
    /* control bar */
    int by = sy + ph;
    fill(sx, by, w, BTNH, C_BODY);
    int playing = i == cur_vid && (v->state == VS_PLAYING || v->state == VS_LOADING);
    int gap = 4 * S, x = sx;
    int pw_ = BTNH;
    ibutton(x, by, playing ? IC_PAUSE : IC_PLAY, playing ? "Pause (Space)" : "Play (Space)", sub0, 1, 0);
    x += pw_ + gap;
    char tm[40], tmp1[20], tmp2[20];
    fmt_time(v->pos_ms, tmp1, sizeof tmp1);
    if (v->dur_ms > 0) { fmt_time(v->dur_ms, tmp2, sizeof tmp2); snprintf(tm, sizeof tm, "%s / %s", tmp1, tmp2); }
    else snprintf(tm, sizeof tm, "%s", tmp1);
    int tw = (int)strlen(tm) * CW;
    int wide_w = v->audio ? 0 : BTNH, vol_w = BTNH;
    int right = tw + gap + (wide_w ? wide_w + gap : 0) + 2 * (vol_w + gap);
    int showbtns = sx + w - x - right >= 40 * S;
    if (!showbtns) right = tw + gap;
    int bar_w = sx + w - x - right;
    if (v->state == VS_ERROR) {
        text_fit(x, by + (BTNH - CH) / 2, sx + w - x, v->err[0] ? v->err : "Cannot play this.", C_WARN);
        v->bx = v->bw = 0;
        return;
    }
    if (bar_w >= 20 * S) {
        int ty = by + BTNH / 2 - 3 * S;
        fill(x, ty, bar_w, 6 * S, RGB(50, 56, 76));
        if (v->dur_ms > 0 && (i == cur_vid || v->pos_ms > 0)) {
            int fw = (int)((long)bar_w * clampi((int)v->pos_ms, 0, (int)v->dur_ms) / v->dur_ms);
            fill(x, ty, fw, 6 * S, LINKCOL);
            fill(x + fw - 2 * S, by + 3 * S, 4 * S, BTNH - 6 * S, RGB(235, 240, 255));
        }
        v->bx = x;
        v->bw = bar_w;
        ahot_nh(x, by, bar_w, BTNH, sub0 + 1);
    } else
        v->bx = v->bw = 0;
    x += bar_w + gap;
    text(x, by + (BTNH - CH) / 2, tm, C_DIM);
    x += tw + gap;
    if (showbtns) {
        ibutton(x, by, IC_VOL_MINUS, "Quieter", sub0 + 2, v->vol > 0, 0);
        x += vol_w + gap;
        ibutton(x, by, IC_VOL_PLUS, "Louder", sub0 + 3, v->vol < 100, 0);
        x += vol_w + gap;
        if (wide_w)
            ibutton(x, by, v->wide ? IC_SMALL : IC_WIDE, v->wide ? "Make the video smaller" : "Make the video as wide as the page", sub0 + 4, 1, 0);
    }
}

static void br_draw(int cx, int cy, int cw, int ch, int focused)
{
    br_media_tick_update();   /* (re)start the timer when pictures are loading or a video wants to autoplay */
    bdraw_focused = focused;
    int tbh = BTNH + 4 * S, stath = CH + 4 * S;
    toolbar_bg(cx, cy, cw, tbh);
    int by = cy + 2 * S, x = cx + 4 * S, gapx = 4 * S;
    int w_go = BTNH;
    tb_begin(x, by);
    tb_icon(IC_BACK, "Back to the previous page (Alt+Left)", BS_BACK, hpos > 0, 0);
    tb_icon(IC_FORWARD, "Forward (Alt+Right)", BS_FWD, hpos + 1 < nhist, 0);
    tb_icon(bload_state ? IC_STOP : IC_RELOAD, bload_state ? "Stop loading this page" : "Load this page again", BS_RELOAD, 1, 0);
    tb_icon(IC_HOME, "Go to the start page", BS_HOME, 1, 0);
    x = tbx + gapx;
    int ux = x, uw = cx + cw - 4 * S - w_go - gapx - ux;
    fill(ux, by, uw, BTNH, C_TEXT_BG);
    outline(ux, by, uw, BTNH, bfocus == 1 ? C_SEL : C_BTN, S);
    {
        int maxc = imax(4, (uw - 8 * S) / CW);
        const char *shown = burl_len > maxc ? burl + burl_len - maxc : burl;
        int tx = text(ux + 4 * S, by + (BTNH - CH) / 2, shown, C_TEXT);
        if (bfocus == 1 && bdraw_focused && blink)
            fill(tx, by + (BTNH - CH) / 2, 2 * S, CH, C_GOOD);
        ahot_nh(ux, by, uw, BTNH, BS_URL);
    }
    tb_begin(ux + uw + gapx, by);
    tb_icon(IC_GO, "Open the address you typed", BS_GO, 1, 0);

    int ay = cy + tbh, ah = ch - tbh - stath, cwid = cw - 12 * S;
    bview_h = ah;
    if (cwid != blayout_w && nbit > 0)
        do_layout(cwid);
    else if (nbit == 0)
        blayout_w = cwid;
    int maxs = imax(0, bdoc_h - ah);
    bscroll = clampi(bscroll, 0, maxs);
    fill(cx, ay, cw, ah, C_TEXT_BG);
    set_clip(cx, ay, cwid, ah);
    int hover_link = -1, nhot = 0;
    for (int i = first_visible(bscroll); i < nbit; i++) {
        struct bitem *it = &bit[i];
        int sy = ay + it->y - bscroll, sx = cx + it->x;
        if (sy >= ay + ah)
            break;
        if (it->type == IT_BREAK || it->type == IT_NL)
            continue;
        if (it->type == IT_HR) {
            fill(cx + it->x, sy, it->w, imax(1, S), RGB(80, 88, 112));
            continue;
        }
        if (sy + it->h <= ay)
            continue;
        if (it->type == IT_VIDEO) {
            vid_draw(it->s, sx, sy, it->w, it->h);
            continue;
        }
        if (it->type == IT_IMG) {
            struct bimg *bi = it->s >= 0 && it->s < nbimgs ? &bimgs[it->s] : NULL;
            if (!bi || it->w <= 0 || it->h <= 0)
                continue;
            int y0 = imax(sy, ay), y1 = imin(sy + it->h, ay + ah), hovered = 0;
            if (it->link >= 0 && y1 > y0 && nhot < 500) {
                ahot(sx, y0, it->w, y1 - y0, BS_LINK + imin(it->link, 30000));
                nhot++;
                hovered = is_hover(sx, y0, it->w, y1 - y0);
                if (hovered) hover_link = it->link;
            }
            if (bi->state == BI_READY && bi->px) {
                blit_img(sx, sy, it->w, it->h, bi->px, bi->w, bi->h);
                if (hovered) outline(sx, sy, it->w, it->h, LINKCOL, S);
            } else if (bi->state == BI_FAIL && it->h <= CH) {
                char lab[100];
                snprintf(lab, sizeof lab, "[%.90s]", it->len > 0 ? arena + it->alt : "image");
                text_fit(sx, sy, it->w, lab, it->link >= 0 ? (hovered ? RGB(190, 220, 255) : LINKCOL) : C_DIM);
            } else {
                fill(sx, sy, it->w, it->h, RGB(26, 30, 44));
                outline(sx, sy, it->w, it->h, hovered ? LINKCOL : RGB(70, 78, 104), S);
                if (it->h >= CH + 8 * S && it->w >= 6 * CW) {
                    const char *t = it->len > 0 ? arena + it->alt : (bi->state == BI_FAIL ? "image" : "...");
                    text_fit(sx + 4 * S, sy + 4 * S, it->w - 8 * S, t, C_DIM);
                }
            }
            continue;
        }
        if (it->type == IT_WORD || it->type == IT_BULLET) {
            uint32_t col = it->color;
            int hovered = 0;
            if (it->link >= 0 && nhot < 500) {
                int y0 = imax(sy, ay), y1 = imin(sy + it->h, ay + ah);
                int hw = it->w + (i + 1 < nbit && bit[i + 1].link == it->link ? CW : 0);
                if (y1 > y0) {
                    ahot(sx, y0, hw, y1 - y0, BS_LINK + imin(it->link, 30000));
                    nhot++;
                    hovered = is_hover(sx, y0, hw, y1 - y0);
                }
            }
            if (it->link >= 0 && bfocus_item >= 0 && bit[bfocus_item].link == it->link && bfocus != 1)
                fill(sx - S, sy, it->w + 2 * S + ((it->flags & BF_SP) ? 0 : 0), it->h, RGB(40, 62, 120));
            if (hovered) {
                col = RGB(190, 220, 255);
                hover_link = it->link;
            }
            text_sc(sx, sy, arena + it->s, col, it->scale * S);
            if (it->flags & BF_UL)
                fill(sx, sy + it->h - 2 * S, it->w, imax(1, S), col);
        } else if (it->type == IT_INPUT) {
            struct binput *b = &binps[it->s];
            b->item = i;
            int foc = bfocus_item == i && bfocus != 1;
            int y0 = imax(sy, ay), y1 = imin(sy + it->h, ay + ah);
            int hovered = 0;
            if (y1 > y0 && nhot < 500) {
                ahot(sx, y0, it->w, y1 - y0, BS_INP + imin(it->s, 20000));
                nhot++;
                hovered = is_hover(sx, y0, it->w, y1 - y0);
            }
            if (it->kind == IK_SUBMIT) {
                fill(sx, sy, it->w, it->h, hovered ? C_BTN_HOV : C_BTN);
                if (foc) outline(sx, sy, it->w, it->h, C_GOOD, S);
                text(sx + CW, sy + 2 * S, b->val, C_TEXT);
            } else if (it->kind == IK_CHECK) {
                text(sx, sy + 2 * S, b->checked ? "[x]" : "[ ]", foc ? C_GOOD : C_TEXT);
            } else {
                fill(sx, sy, it->w, it->h, RGB(10, 12, 18));
                outline(sx, sy, it->w, it->h, foc ? C_GOOD : RGB(90, 98, 124), S);
                int maxc = imax(1, (it->w - 8 * S) / CW);
                char shown[220];
                if (it->kind == IK_PASSWORD) { memset(shown, '*', (size_t)b->vlen); shown[b->vlen] = 0; }
                else snprintf(shown, sizeof shown, "%s", b->val);
                int sl = (int)strlen(shown);
                const char *p = sl > maxc - 1 ? shown + sl - (maxc - 1) : shown;
                int tx = text(sx + 4 * S, sy + 2 * S, p, C_TEXT);
                if (bfocus == 2 && foc && bdraw_focused && blink)
                    fill(tx, sy + 2 * S, 2 * S, CH, C_GOOD);
            }
        }
    }
    clip_reset();
    set_clip(cx, cy, cw, ch);
    if (nbit == 0 && !bload_state)
        text(cx + 10 * S, ay + 10 * S, "Nothing to show. Press Home for the start page.", C_DIM);
    /* scroll bar */
    int sbx = cx + cw - 10 * S;
    fill(sbx, ay, 10 * S, ah, RGB(26, 29, 40));
    sb_track_y = ay;
    sb_track_h = ah;
    if (maxs > 0) {
        int th = imax(20 * S, (int)((long)ah * ah / bdoc_h));
        int ty = ay + (int)((long)(ah - th) * bscroll / maxs);
        sb_y = ty;
        sb_h = th;
        fill(sbx + S, ty, 8 * S, th, RGB(96, 106, 140));
        ahot_nh(sbx, ay, 10 * S, ah, BS_SCROLL);
    }
    /* status bar; when the pointer is over a link it shows where the link goes */
    int sy = ay + ah;
    fill(cx, sy, cw, stath, C_BODY);
    if (hover_link >= 0 && hover_link < nblinks) {
        char t[300];
        snprintf(t, sizeof t, "%.290s", blinks[hover_link]);
        text_fit(cx + 4 * S, sy + 2 * S, cw - 8 * S, t, C_GOOD);
    } else {
        text_fit(cx + 4 * S, sy + 2 * S, cw - 8 * S, bstatus, bload_state ? C_WARN : C_DIM);
    }
    if (hover_link != bhover_drawn) {   /* the status bar is outside the area that was repainted: ask for it */
        bhover_drawn = hover_link;
        damage(cx, sy, cw, stath);
    }
}

/* ================================================================== input */
static void br_click(int sub, int x, int y, int btn)
{
    if (btn != 1)
        return;
    if (sub >= BS_VID) {
        int vi = (sub - BS_VID) / 8, act = (sub - BS_VID) % 8;
        if (vi < nbvids) {
            struct bvid *v = &bvids[vi];
            switch (act) {
            case 0: vid_toggle(vi); break;
            case 1:
                if (v->bw > 0 && v->dur_ms > 0)
                    vid_seek(vi, (long)clampi(x - v->bx, 0, v->bw) * v->dur_ms / v->bw);
                break;
            case 2: vid_volume(vi, -10); break;
            case 3: vid_volume(vi, 10); break;
            case 4: v->wide ^= 1; relayout_keep(); break;
            }
        }
    } else if (sub >= BS_INP) {
        int idx = sub - BS_INP;
        if (idx < nbinps && binps[idx].item >= 0 && binps[idx].item < nbit) {
            bfocus_item = binps[idx].item;
            bfocus = 0;
            activate_item(binps[idx].item);
        }
    } else if (sub >= BS_LINK) {
        int l = sub - BS_LINK;
        if (l < nblinks)
            br_go(blinks[l], 1);
    } else {
        switch (sub) {
        case BS_BACK: br_back(); break;
        case BS_FWD: br_forward(); break;
        case BS_RELOAD: br_reload(); break;
        case BS_HOME: br_go("about:home", 1); break;
        case BS_GO: br_go(burl, 1); break;
        case BS_URL: bfocus = 1; burl_fresh = 1; break;
        case BS_SCROLL:
            if (y < sb_y) bscroll -= bview_h - CH;
            else if (y > sb_y + sb_h) bscroll += bview_h - CH;
            break;
        }
    }
    damage_win(APP_BROWSER);
}

static void br_type_into(char *buf, int *len, int max, int code)
{
    if (code == KEY_BACKSPACE) {
        while (*len > 0 && ((unsigned char)buf[*len - 1] & 0xC0) == 0x80) (*len)--;
        if (*len > 0) (*len)--;
        buf[*len] = 0;
        return;
    }
    char c = key_char(code);
    if (c && *len < max - 1) {
        buf[(*len)++] = c;
        buf[*len] = 0;
    }
}

static int br_key(int code)
{
    int ctrl = ctrl_down(), alt = alt_down();
    if (ctrl && code == KEY_L) { bfocus = 1; burl_fresh = 1; damage_win(APP_BROWSER); return 1; }
    if (ctrl && code == KEY_S) { br_save(); damage_win(APP_BROWSER); return 1; }
    if ((ctrl && code == KEY_R) || code == KEY_F5) { br_reload(); return 1; }
    if (alt && code == KEY_LEFT) { br_back(); return 1; }
    if (alt && code == KEY_RIGHT) { br_forward(); return 1; }
    if (alt && code == KEY_HOME) { br_go("about:home", 1); return 1; }
    if (code == KEY_ESC) {
        if (bload_state) { br_reload(); return 1; }
        if (bfocus) { bfocus = 0; damage_win(APP_BROWSER); return 1; }
        return 0;
    }
    if (bfocus == 1) {
        if (code == KEY_ENTER || code == KEY_KPENTER) { br_go(burl, 1); return 1; }
        if (code == KEY_TAB) { bfocus = 0; focus_move(shift_down() ? -1 : 1); damage_win(APP_BROWSER); return 1; }
        if (ctrl && code == KEY_U) { burl[0] = 0; burl_len = 0; burl_fresh = 0; damage_win(APP_BROWSER); return 1; }
        if (ctrl || alt) return 0;
        if (code == KEY_BACKSPACE) { burl_fresh = 0; br_type_into(burl, &burl_len, (int)sizeof burl, code); damage_win(APP_BROWSER); return 1; }
        char c = key_char(code);
        if (c) {
            if (burl_fresh) { burl_len = 0; burl[0] = 0; burl_fresh = 0; }
            br_type_into(burl, &burl_len, (int)sizeof burl, code);
            damage_win(APP_BROWSER);
            return 1;
        }
        return 0;
    }
    if (bfocus == 2 && bfocus_item >= 0 && bfocus_item < nbit && bit[bfocus_item].type == IT_INPUT) {
        struct binput *b = &binps[bit[bfocus_item].s];
        if (code == KEY_ENTER || code == KEY_KPENTER) {
            int btn = -1;
            for (int i = 0; i < nbinps; i++)
                if (binps[i].form == b->form && binps[i].kind == IK_SUBMIT) { btn = i; break; }
            form_submit(b->form, btn);
            return 1;
        }
        if (code == KEY_TAB) { focus_move(shift_down() ? -1 : 1); return 1; }
        if (ctrl && code == KEY_U) { b->val[0] = 0; b->vlen = 0; damage_win(APP_BROWSER); return 1; }
        if (ctrl || alt) return 0;
        if (code == KEY_BACKSPACE || key_char(code)) {
            br_type_into(b->val, &b->vlen, (int)sizeof b->val, code);
            damage_win(APP_BROWSER);
            return 1;
        }
        return 0;
    }
    int page = imax(CH, bview_h - 2 * CH);
    switch (code) {
    case KEY_UP: bscroll -= 3 * CH; break;
    case KEY_DOWN: bscroll += 3 * CH; break;
    case KEY_PAGEUP: bscroll -= page; break;
    case KEY_PAGEDOWN: bscroll += page; break;
    case KEY_SPACE:
        if (!shift_down() && cur_vid >= 0 && cur_vid < nbvids && (bvids[cur_vid].state == VS_PLAYING || bvids[cur_vid].state == VS_PAUSED || bvids[cur_vid].state == VS_LOADING)) {
            vid_toggle(cur_vid);
            return 1;
        }
        bscroll += shift_down() ? -page : page;
        break;
    case KEY_HOME: bscroll = 0; break;
    case KEY_END: bscroll = bdoc_h; break;
    case KEY_BACKSPACE: br_back(); return 1;
    case KEY_TAB: focus_move(shift_down() ? -1 : 1); return 1;
    case KEY_ENTER: case KEY_KPENTER:
        if (bfocus_item >= 0) { activate_item(bfocus_item); return 1; }
        return 0;
    default: return 0;
    }
    damage_win(APP_BROWSER);
    return 1;
}

static void br_wheel(int dir)
{
    bscroll += dir * 3 * CH;
    damage_win(APP_BROWSER);
}

static long last_relayout_ms;

static void br_media_tick_update(void)
{
    apps[APP_BROWSER].tickms = media_active() ? 100 : 0;
}

static void br_tick(long now)
{
    if (relayout_pending && now - last_relayout_ms >= 150) {
        last_relayout_ms = now;
        relayout_pending = 0;
        relayout_keep();
    }
    for (int i = 0; i < nbvids; i++)
        if (bvids[i].autoplay && bvids[i].dw > 0 && !relayout_pending) {
            bvids[i].autoplay = 0;
            vid_start(i, 0);
        }
    if (cur_vid >= 0 && cur_vid < nbvids && pl_pid > 0 && !bvids[cur_vid].audio) {
        struct bvid *v = &bvids[cur_vid];
        if (v->dw > 0 && ((v->dw & ~1) != pl_w || (v->dh & ~1) != pl_h))
            vid_start(cur_vid, v->pos_ms);          /* the picture got a different size: restart at the same place */
    }
    br_media_tick_update();
}

static void br_on_close(void)
{
    if (cur_vid >= 0 && cur_vid < nbvids && (bvids[cur_vid].state == VS_PLAYING || bvids[cur_vid].state == VS_LOADING))
        bvids[cur_vid].state = VS_PAUSED;
    player_stop();
}

static void br_on_open(void)
{
    if (nhist == 0 && !bload_state && nbit == 0)
        br_go("about:home", 1);
    damage_win(APP_BROWSER);
}

static void br_get_title(char *out, size_t n)
{
    if (btitle[0]) {
        char t[200], a[200];
        snprintf(t, sizeof t, "%.150s", btitle);
        char *s = t;
        while (*s == ' ') s++;
        utf8_ascii(s, a, sizeof a);
        snprintf(out, n, "%.120s - Web browser", a);
    } else
        snprintf(out, n, "Web browser");
}

static const struct app app_browser_def = {"Browser", "Web browser", 720, 500, br_draw, br_click, br_key, br_wheel, br_tick,
                                           br_on_open, br_on_close, br_get_title, 0};
