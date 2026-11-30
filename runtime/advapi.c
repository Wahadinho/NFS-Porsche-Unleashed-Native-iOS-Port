/* ADVAPI32 registry, kept in a .reg text file in the game directory.
   First run: seeded from the game's RegSetup.reg. */
#include "rt.h"
#include <strings.h>
#include <ctype.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)

typedef struct Val { char *key, *name; uint32_t type, len; uint8_t *data; } Val;
static Val *vals; static int nvals, cap;
static char **keys; static int nkeys, kcap;
static char store[1100];

static void add_key(const char *k) {
    for (int i = 0; i < nkeys; i++) if (!strcasecmp(keys[i], k)) return;
    if (nkeys == kcap) keys = realloc(keys, (kcap = kcap * 2 + 16) * sizeof *keys);
    keys[nkeys++] = strdup(k);
}
static bool has_key(const char *k) {
    for (int i = 0; i < nkeys; i++) if (!strcasecmp(keys[i], k)) return true;
    return false;
}
static Val *find_val(const char *k, const char *n) {
    for (int i = 0; i < nvals; i++) if (!strcasecmp(vals[i].key, k) && !strcasecmp(vals[i].name, n)) return &vals[i];
    return NULL;
}
static void set_val(const char *k, const char *n, uint32_t type, const uint8_t *d, uint32_t len) {
    add_key(k);
    Val *v = find_val(k, n);
    if (!v) {
        if (nvals == cap) vals = realloc(vals, (cap = cap * 2 + 32) * sizeof *vals);
        v = &vals[nvals++];
        v->key = strdup(k); v->name = strdup(n); v->data = NULL;
    }
    free(v->data);
    v->type = type; v->len = len; v->data = malloc(len + 1);
    memcpy(v->data, d, len); v->data[len] = 0;
}

static const char *root_name(const char *s) {
    if (!strncasecmp(s, "HKEY_LOCAL_MACHINE", 18)) return "HKLM";
    if (!strncasecmp(s, "HKEY_CURRENT_USER", 17)) return "HKCU";
    return NULL;
}
/* parse a quoted .reg string at *p, unescaping \\ and \" */
static char *reg_str(char **p) {
    char *s = *p + 1, *o = s, *r = s;
    while (*s && *s != '"') { if (*s == '\\' && s[1]) s++; *o++ = *s++; }
    char *end = *s ? s + 1 : s;   /* before the terminator overwrites the closing quote */
    *o = 0; *p = end;
    return r;
}
static bool load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[4096], key[512] = "";
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') {
            char *e = strrchr(line, ']'); if (e) *e = 0;
            const char *r = root_name(line + 1);
            if (!r) { key[0] = 0; continue; }
            snprintf(key, sizeof key, "%s%s", r, strchr(line + 1, '\\') ?: "");
            add_key(key);
        } else if (line[0] == '"' && key[0]) {
            char *p = line;
            char *name = reg_str(&p);
            if (*p++ != '=') continue;
            if (*p == '"') { char *v = reg_str(&p); set_val(key, name, 1, (uint8_t *)v, strlen(v) + 1); }
            else if (!strncmp(p, "dword:", 6)) { uint32_t d = strtoul(p + 6, NULL, 16); set_val(key, name, 4, (uint8_t *)&d, 4); }
            else if (!strncmp(p, "hex:", 4)) {
                uint8_t buf[2048]; uint32_t n = 0;
                for (p += 4; *p && n < sizeof buf; ) { buf[n++] = strtoul(p, &p, 16); if (*p == ',') p++; else break; }
                set_val(key, name, 3, buf, n);
            }
        } else if (line[0] == '@' && key[0]) {
            char *p = line + 2;
            if (*p == '"') { char *v = reg_str(&p); set_val(key, "", 1, (uint8_t *)v, strlen(v) + 1); }
        }
    }
    fclose(f);
    return true;
}
static void save(void) {
    FILE *f = fopen(store, "w");
    if (!f) { LOG("cannot write %s", store); return; }
    fprintf(f, "REGEDIT4\n");
    for (int k = 0; k < nkeys; k++) {
        const char *rest = keys[k] + 4;
        fprintf(f, "\n[%s%s]\n", !strncmp(keys[k], "HKLM", 4) ? "HKEY_LOCAL_MACHINE" : "HKEY_CURRENT_USER", rest);
        for (int i = 0; i < nvals; i++) {
            Val *v = &vals[i];
            if (strcasecmp(v->key, keys[k])) continue;
            fputc('"', f);
            for (const char *s = v->name; *s; s++) { if (*s == '"' || *s == '\\') fputc('\\', f); fputc(*s, f); }
            fputs("\"=", f);
            if (v->type == 4 && v->len == 4) fprintf(f, "dword:%08x\n", *(uint32_t *)v->data);
            else if (v->type == 1 && v->len && !memchr(v->data, 0, v->len - 1)) {
                fputc('"', f);
                for (const char *s = (char *)v->data; *s; s++) { if (*s == '"' || *s == '\\') fputc('\\', f); fputc(*s, f); }
                fputs("\"\n", f);
            } else {
                fputs("hex:", f);
                for (uint32_t j = 0; j < v->len; j++) fprintf(f, "%s%02x", j ? "," : "", v->data[j]);
                fputc('\n', f);
            }
        }
    }
    fclose(f);
}

static bool key_path(uint32_t h, const char *sub, char *out, size_t n) {
    const char *base;
    if (h == 0x80000002u) base = "HKLM";
    else if (h == 0x80000001u) base = "HKCU";
    else { Handle *x = handle_get(h); if (!x || x->kind != H_KEY) return false; base = x->p; }
    if (sub && *sub) snprintf(out, n, "%s\\%s", base, sub); else snprintf(out, n, "%s", base);
    size_t l = strlen(out);
    while (l && out[l - 1] == '\\') out[--l] = 0;
    return true;
}
static uint32_t open_key(uint32_t h, uint32_t sub, uint32_t out, bool create) {
    char p[1024];
    if (!key_path(h, gstr(sub), p, sizeof p)) return 6;
    if (!has_key(p)) {
        if (!create) { TRACE("RegOpenKey %s: not found", p); return 2; }
        add_key(p); save();
    }
    wr32(out, handle_new(H_KEY, strdup(p)));
    return 0;
}
K(RegOpenKeyExA) { return open_key(a[0], a[1], a[4], false); }
K(RegOpenKeyA) { return open_key(a[0], a[1], a[2], false); }
K(RegCreateKeyA) { return open_key(a[0], a[1], a[2], true); }
K(RegCloseKey) {
    Handle *x = handle_get(a[0]);
    if (x && x->kind == H_KEY) { free(x->p); handle_free(a[0]); }
    return 0;
}
K(RegFlushKey) { save(); return 0; }
K(RegQueryValueExA) {   /* (key, name, reserved, *type, data, *cb) */
    char p[1024];
    if (!key_path(a[0], NULL, p, sizeof p)) return 6;
    Val *v = find_val(p, gstr(a[1]) ?: "");
    TRACE("RegQueryValueEx %s\\%s -> %s", p, gstr(a[1]) ?: "", v ? (v->type == 1 ? (char *)v->data : "(binary)") : "missing");
    if (!v) return 2;
    if (a[3]) wr32(a[3], v->type);
    uint32_t rc = 0;
    if (a[4]) {
        if (!a[5] || rd32(a[5]) < v->len) rc = 234;
        else memcpy(MEM + a[4], v->data, v->len);
    }
    if (a[5]) wr32(a[5], v->len);
    return rc;
}
K(RegSetValueExA) {   /* (key, name, reserved, type, data, cb) */
    char p[1024];
    if (!key_path(a[0], NULL, p, sizeof p)) return 6;
    set_val(p, gstr(a[1]) ?: "", a[3], MEM + a[4], a[5]);
    save();
    return 0;
}
K(GetUserNameA) {
    const char *u = "Player";
    if (rd32(a[1]) < strlen(u) + 1) { wr32(a[1], strlen(u) + 1); set_last_error(122); return 0; }
    strcpy(gstr(a[0]), u); wr32(a[1], strlen(u) + 1);
    return 1;
}

#define S(n, k) {"advapi32", #n, n, k, false}
static const Import T[] = {
    S(RegOpenKeyExA, 5), S(RegOpenKeyA, 3), S(RegCreateKeyA, 3), S(RegCloseKey, 1), S(RegFlushKey, 1),
    S(RegQueryValueExA, 6), S(RegSetValueExA, 6), S(GetUserNameA, 2),
};

void registry_init(void) {
    snprintf(store, sizeof store, "%s/nfspu_registry.reg", GAME_DIR);
    if (!load(store)) {
        char p[1100];
        snprintf(p, sizeof p, "%s/RegSetup.reg", GAME_DIR);
        if (!load(p)) LOG("warning: no registry (%s missing)", p);
        save();
    }
    /* nfs5.exe checks the DirectX version: report DirectX 7 (the game's own DirectX use is emulated) */
    if (!find_val("HKLM\\Software\\Microsoft\\DirectX", "Version")) {
        const char *v = "4.07.00.0700";
        set_val("HKLM\\Software\\Microsoft\\DirectX", "Version", 1, (const uint8_t *)v, strlen(v) + 1);
        save();
    }
    register_imports(T, sizeof T / sizeof T[0]);
}
