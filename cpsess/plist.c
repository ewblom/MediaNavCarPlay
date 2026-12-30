// Binary property lists: writes the ones we send, and looks up values in those of the iPhone.
//
// Every offset is checked.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

enum {
    P_DICT,
    P_ARRAY,
    P_TEXT,
    P_DATA,
    P_INT,
    P_BOOL
};

typedef struct {
    u8 type;
    const char *key;
    const void *p;
    u32 n;
    unsigned long long v;
    i32 first, last, next, count;
} Pnode;

static Pnode plist_nodes[512];
static i32 plist_node_count, plist_bad;
static u8 plist_text[512];
static u32 plist_text_length;

static i32 p_new(i32 up, const char *key, u32 type) {
    Pnode *x;
    if (plist_node_count == 512) {
        plist_bad = 1;
        return 0;
    }
    x = &plist_nodes[plist_node_count];
    memset(x, 0, sizeof *x);
    x->type = (u8)type;
    x->key = key;
    x->first = x->last = x->next = -1;
    if (up >= 0) {
        if (plist_nodes[up].last >= 0) {
            plist_nodes[plist_nodes[up].last].next = plist_node_count;
        } else {
            plist_nodes[up].first = plist_node_count;
        }
        plist_nodes[up].last = plist_node_count;
        ++plist_nodes[up].count;
    }
    return plist_node_count++;
}

static i32 p_root(void) {
    plist_node_count = plist_bad = 0;
    plist_text_length = 0;
    return p_new(-1, NULL, P_DICT);
}

static i32 p_dict(i32 up, const char *key) {
    return p_new(up, key, P_DICT);
}

static i32 p_array(i32 up, const char *key) {
    return p_new(up, key, P_ARRAY);
}

static void p_int(i32 up, const char *key, unsigned long long v) {
    i32 i = p_new(up, key, P_INT);
    plist_nodes[i].v = v;
}

static void p_bool(i32 up, const char *key, int v) {
    i32 i = p_new(up, key, P_BOOL);
    plist_nodes[i].v = (u32)v;
}

static void p_text(i32 up, const char *key, const char *s) {
    i32 i = p_new(up, key, P_TEXT);
    plist_nodes[i].p = s;
    plist_nodes[i].n = strlen(s);
}

static void p_data(i32 up, const char *key, const void *d, u32 n) {
    i32 i = p_new(up, key, P_DATA);
    plist_nodes[i].p = d;
    plist_nodes[i].n = n;
}

static u8 *plist_out;
static u32 plist_out_length, plist_out_max;

static void w_n(const void *d, u32 n) {
    if (n > plist_out_max - plist_out_length) {
        plist_bad = 1;
        return;
    }
    if (n) {
        memcpy(plist_out + plist_out_length, d, n);
    }
    plist_out_length += n;
}

static void w_be(unsigned long long v, u32 n) {
    u8 b[8];
    u32 i;
    for (i = 0; i < n; ++i) {
        b[i] = (u8)(v >> 8 * (n - 1 - i));
    }
    w_n(b, n);
}

static void w_int(unsigned long long v) {
    u32 s = v < 256 ? 0 : v < 65536 ? 1 : v >> 32 ? 3 : 2;
    w_be(0x10 | s, 1);
    w_be(v, 1u << s);
}

static void w_mark(u32 kind, u32 n) {
    if (n < 15) {
        w_be(kind << 4 | n, 1);
    } else {
        w_be(kind << 4 | 15, 1);
        w_int(n);
    }
}

// Values are numbered as they were made, their names after them. Returns the size, 0 = no room
static u32 p_write(u8 *to, u32 max) {
    static u32 at[513];
    u32 total = (u32)plist_node_count, i, k, table;
    i32 c;
    static u16 name[256];
    for (i = 0; i < (u32)plist_node_count; ++i) {
        if (plist_nodes[i].key) {
            name[i] = (u16)total++;
        }
    }
    plist_out = to;
    plist_out_length = 0;
    plist_out_max = max;
    w_n("bplist00", 8);
    for (i = 0; i < (u32)plist_node_count; ++i) {
        Pnode *x = &plist_nodes[i];
        at[i] = plist_out_length;
        switch (x->type) {
        case P_DICT:
            w_mark(13, (u32)x->count);
            for (c = x->first; c >= 0; c = plist_nodes[c].next) {
                w_be(name[c], 2);
            }
            for (c = x->first; c >= 0; c = plist_nodes[c].next) {
                w_be((u32)c, 2);
            }
            break;
        case P_ARRAY:
            w_mark(10, (u32)x->count);
            for (c = x->first; c >= 0; c = plist_nodes[c].next) {
                w_be((u32)c, 2);
            }
            break;
        case P_TEXT:
            w_mark(5, x->n);
            w_n(x->p, x->n);
            break;
        case P_DATA:
            w_mark(4, x->n);
            w_n(x->p, x->n);
            break;
        case P_INT:
            w_int(x->v);
            break;
        default:
            w_be(x->v ? 9 : 8, 1);
        }
    }
    for (i = 0; i < (u32)plist_node_count; ++i) {
        if (plist_nodes[i].key) {
            k = strlen(plist_nodes[i].key);
            at[name[i]] = plist_out_length;
            w_mark(5, k);
            w_n(plist_nodes[i].key, k);
        }
    }
    table = plist_out_length;
    for (i = 0; i < total; ++i) {
        w_be(at[i], 4);
    }
    w_be(0, 6);
    w_be(4, 1);
    w_be(2, 1);
    w_be(total, 8);
    w_be(0, 8);
    w_be(table, 8);
    return plist_bad ? 0 : plist_out_length;
}

// ---- reading. An object is the place of its first byte, 0 = none ----------------------------------------------------
typedef struct {
    const u8 *b;
    u32 n, count, table, os, rs;
} Pl;

static u32 r_be(const Pl *p, u32 at, u32 n) {
    u32 v = 0;
    if (at > p->n || n > p->n - at) {
        return 0xFFFFFFFFu;
    }
    while (n--) {
        v = v << 8 | p->b[at++];
    }
    return v;
}

static u32 pl_obj(const Pl *p, u32 ref) {
    u32 o;
    if (ref >= p->count) {
        return 0;
    }
    o = r_be(p, p->table + ref * p->os, p->os);
    return o >= 8 && o < p->table ? o : 0;
}

static u32 pl_open(Pl *p, const u8 *b, u32 n) {
    p->b = b;
    p->n = n;
    if (n < 41 || memcmp(b, "bplist0", 7)) {
        return 0;
    }
    p->os = b[n - 26];
    p->rs = b[n - 25];
    p->count = be32(b + n - 20);
    p->table = be32(b + n - 4);
    if (!p->os || p->os > 4 || !p->rs || p->rs > 2 || p->table < 8 || p->table > n - 32 ||
        p->count > (n - 32 - p->table) / p->os || be32(b + n - 24) || be32(b + n - 8)) {
        return 0;
    }
    return pl_obj(p, be32(b + n - 12));
}

// Length of a value, and where its content starts.
static u32 pl_len(const Pl *p, u32 o, u32 *at) {
    u32 n = p->b[o] & 15, k;
    *at = o + 1;
    if (n == 15) {
        k = p->b[o + 1];
        if (k >> 4 != 1 || (k & 15) > 2) {
            return 0;
        }
        k = 1u << (k & 15);
        n = r_be(p, o + 2, k);
        *at = o + 2 + k;
    }
    return *at > p->table || n > p->table - *at ? 0 : n;
}

static u32 pl_kind(const Pl *p, u32 o) {
    return o ? p->b[o] >> 4 : 0;
}

static u32 pl_items(const Pl *p, u32 o, u32 *at) {
    u32 n;
    if (pl_kind(p, o) != 10 && pl_kind(p, o) != 13) {
        return 0;
    }
    n = pl_len(p, o, at);
    return n * p->rs * (pl_kind(p, o) == 13 ? 2 : 1) > p->table - *at ? 0 : n;
}

// of a dictionary: the name
static u32 pl_item(const Pl *p, u32 o, u32 i) {
    u32 at, n = pl_items(p, o, &at);
    return i < n ? pl_obj(p, r_be(p, at + i * p->rs, p->rs)) : 0;
}

static u32 pl_get(const Pl *p, u32 o, const char *key) {
    u32 at, n, i, k, s, t, len = strlen(key);
    if (pl_kind(p, o) != 13) {
        return 0;
    }
    n = pl_items(p, o, &at);
    for (i = 0; i < n; ++i) {
        k = pl_item(p, o, i);
        if (pl_kind(p, k) == 5 && (s = pl_len(p, k, &t)) == len && !memcmp(p->b + t, key, len)) {
            return pl_obj(p, r_be(p, at + (n + i) * p->rs, p->rs));
        }
    }
    return 0;
}

static int pl_int(const Pl *p, u32 o, unsigned long long *v) {
    u32 s, i;
    if (pl_kind(p, o) != 1 || (s = p->b[o] & 15) > 4 || (s = 1u << s) > p->table - o - 1) {
        return 0;
    }
    *v = 0;
    for (i = 0; i < s; ++i) {
        *v = *v << 8 | p->b[o + 1 + i];
    }
    return 1;
}

static u32 pl_num(const Pl *p, u32 o) {
    unsigned long long v;
    return pl_int(p, o, &v) && !(v >> 32) ? (u32)v : 0;
}

// Names and numbers of anything, for messages that hold no personal data. Texts and data are left out.
static void pl_show(const Pl *p, u32 o, u32 deep) {
    u32 at, n = pl_items(p, o, &at), i, k, t, q = pl_kind(p, o);
    unsigned long long v;
    if (q == 13 || q == 10) {
        rpt_c(q == 13 ? '{' : '[');
        for (i = 0; i < n && i < 24 && deep; ++i) {
            if (i) {
                rpt_c(' ');
            }
            if (q == 13) {
                k = pl_item(p, o, i);
                if (pl_kind(p, k) == 5) {
                    u32 s = pl_len(p, k, &t);
                    clean(p->b + t, s > 40 ? 40 : s);
                }
                rpt_c('=');
            }
            pl_show(p, pl_obj(p, r_be(p, at + (q == 13 ? n + i : i) * p->rs, p->rs)), deep - 1);
        }
        rpt_c(q == 13 ? '}' : ']');
    } else if (q == 1 && pl_int(p, o, &v)) {
        if (v >> 63) {
            rpt_c('-');
            v = 0 - v;
        }
        if (v >> 32) {
            rpt_s("(large)");
        } else {
            rpt_u((u32)v);
        }
    } else if (q == 0 && o) {
        rpt_s(p->b[o] == 9 ? "yes" : p->b[o] == 8 ? "no" : "?");
    } else {
        rpt_c('*');
    }
}

// Writes the names in a dictionary to the report, never the values: those can hold the iPhone's name and addresses.
static void pl_names(const Pl *p, u32 o) {
    u32 at, n = pl_kind(p, o) == 13 ? pl_items(p, o, &at) : 0, i, t, k;
    for (i = 0; i < n && i < 40; ++i) {
        k = pl_item(p, o, i);
        rpt_c(' ');
        if (pl_kind(p, k) == 5) {
            u32 s = pl_len(p, k, &t);
            clean(p->b + t, s > 40 ? 40 : s);
        }
    }
}
