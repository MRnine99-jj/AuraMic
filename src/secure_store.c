#include "voicefloat.h"
#include <wincrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define DPAPI_PREFIX "dpapi:"
#define DPAPI_PREFIX_LEN 6

int vf_secret_protect(const char *plain, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!plain || !*plain) return 1;
    if (strncmp(plain, DPAPI_PREFIX, DPAPI_PREFIX_LEN) == 0) {
        strncpy_s(out, cap, plain, _TRUNCATE);
        return 1;
    }

    size_t plen = strlen(plain);
    DATA_BLOB in_blob;
    in_blob.pbData = (BYTE *)plain;
    in_blob.cbData = (DWORD)plen;

    DATA_BLOB out_blob;
    ZeroMemory(&out_blob, sizeof(out_blob));

    if (!CryptProtectData(&in_blob, L"AuraMic", NULL, NULL, NULL,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob)) {
        return 0;
    }

    DWORD b64_len = 0;
    int ok = 0;
    if (CryptBinaryToStringA(out_blob.pbData, out_blob.cbData,
                             CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                             NULL, &b64_len) &&
        (size_t)b64_len + DPAPI_PREFIX_LEN + 1 <= cap) {
        memcpy(out, DPAPI_PREFIX, DPAPI_PREFIX_LEN);
        if (CryptBinaryToStringA(out_blob.pbData, out_blob.cbData,
                                 CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                                 out + DPAPI_PREFIX_LEN, &b64_len)) {
            out[DPAPI_PREFIX_LEN + b64_len] = '\0';
            /* Trim any stray CR/LF/whitespace */
            size_t n = strlen(out);
            while (n > DPAPI_PREFIX_LEN && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ')) {
                out[--n] = '\0';
            }
            ok = 1;
        }
    }

    if (out_blob.pbData) {
        SecureZeroMemory(out_blob.pbData, out_blob.cbData);
        LocalFree(out_blob.pbData);
    }
    if (!ok) out[0] = '\0';
    return ok;
}

int vf_secret_unprotect(const char *stored, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!stored || !*stored) return 1;
    if (strncmp(stored, DPAPI_PREFIX, DPAPI_PREFIX_LEN) != 0) {
        strncpy_s(out, cap, stored, _TRUNCATE);
        return 1;
    }

    const char *b64 = stored + DPAPI_PREFIX_LEN;
    DWORD bin_len = 0;
    if (!CryptStringToBinaryA(b64, 0, CRYPT_STRING_BASE64, NULL, &bin_len, NULL, NULL) || bin_len == 0) {
        return 0;
    }

    BYTE *bin = (BYTE *)malloc(bin_len);
    if (!bin) return 0;

    int ok = 0;
    if (CryptStringToBinaryA(b64, 0, CRYPT_STRING_BASE64, bin, &bin_len, NULL, NULL)) {
        DATA_BLOB in_blob;
        in_blob.pbData = bin;
        in_blob.cbData = bin_len;

        DATA_BLOB plain_blob;
        ZeroMemory(&plain_blob, sizeof(plain_blob));

        if (CryptUnprotectData(&in_blob, NULL, NULL, NULL, NULL,
                               CRYPTPROTECT_UI_FORBIDDEN, &plain_blob)) {
            if (plain_blob.cbData < cap) {
                memcpy(out, plain_blob.pbData, plain_blob.cbData);
                out[plain_blob.cbData] = '\0';
                ok = 1;
            }
            if (plain_blob.pbData) {
                SecureZeroMemory(plain_blob.pbData, plain_blob.cbData);
                LocalFree(plain_blob.pbData);
            }
        }
    }

    SecureZeroMemory(bin, bin_len);
    free(bin);
    if (!ok) out[0] = '\0';
    return ok;
}

/* Decode a JSON string literal starting at the opening '"' (returns pointer right after closing '"') */
static const char *read_json_str(const char *p, char *out, size_t cap, int *ok) {
    *ok = 0;
    if (!p || *p != '"') return p;
    p++;
    size_t j = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            char ch = *p;
            if (ch == 'n') ch = '\n';
            else if (ch == 'r') ch = '\r';
            else if (ch == 't') ch = '\t';
            else if (ch == 'b') ch = '\b';
            else if (ch == 'f') ch = '\f';
            else if (ch == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                     isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hx[5] = { p[1], p[2], p[3], p[4], 0 };
                unsigned int cp = (unsigned int)strtoul(hx, NULL, 16);
                p += 4;
                if (cp < 0x80 && j + 1 < cap) { out[j++] = (char)cp; }
                else if (cp < 0x800 && j + 2 < cap) {
                    out[j++] = (char)(0xC0 | (cp >> 6));
                    out[j++] = (char)(0x80 | (cp & 0x3F));
                } else if (j + 3 < cap) {
                    out[j++] = (char)(0xE0 | (cp >> 12));
                    out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[j++] = (char)(0x80 | (cp & 0x3F));
                }
                p++;
                continue;
            }
            if (j + 1 < cap) out[j++] = ch;
            p++;
        } else {
            if (j + 1 < cap) out[j++] = *p;
            p++;
        }
    }
    if (*p != '"') return p;
    if (out && cap > 0) out[j] = '\0';
    *ok = 1;
    return p + 1;
}

static size_t append_json_escaped(const char *in, char *out, size_t pos, size_t cap) {
    for (size_t i = 0; in && in[i] && pos + 7 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[pos++] = '\\'; out[pos++] = (char)c; }
        else if (c == '\n') { out[pos++] = '\\'; out[pos++] = 'n'; }
        else if (c == '\r') { out[pos++] = '\\'; out[pos++] = 'r'; }
        else if (c == '\t') { out[pos++] = '\\'; out[pos++] = 't'; }
        else if (c < 0x20)  { pos += (size_t)snprintf(out + pos, cap - pos, "\\u%04x", c); }
        else { out[pos++] = (char)c; }
    }
    return pos;
}

char *vf_secret_transform_json_keys(const char *json, int protect) {
    if (!json) return NULL;
    static const char *KEY = "\"apiKey\"";
    const size_t klen = strlen(KEY);

    size_t count = 0;
    const char *scan = json;
    while ((scan = strstr(scan, KEY)) != NULL) {
        const char *p = scan + klen;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ':') count++;
        scan += klen;
    }

    size_t in_len = strlen(json);
    size_t cap = in_len + count * 1400 + 64;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;

    size_t w = 0;
    const char *r = json;
    while (*r && w + 1 < cap) {
        const char *hit = strstr(r, KEY);
        if (!hit) {
            size_t rem = strlen(r);
            if (w + rem >= cap) rem = cap - 1 - w;
            memcpy(out + w, r, rem);
            w += rem;
            break;
        }
        const char *after_key = hit + klen;
        const char *p = after_key;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != ':') {
            size_t chunk = (size_t)(after_key - r);
            if (w + chunk >= cap) chunk = cap - 1 - w;
            memcpy(out + w, r, chunk);
            w += chunk;
            r = after_key;
            continue;
        }
        p++;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '"') {
            size_t chunk = (size_t)(p - r);
            if (w + chunk >= cap) chunk = cap - 1 - w;
            memcpy(out + w, r, chunk);
            w += chunk;
            r = p;
            continue;
        }

        /* Copy everything up to opening quote of value */
        size_t prefix = (size_t)(p - r);
        if (w + prefix + 2 >= cap) break;
        memcpy(out + w, r, prefix);
        w += prefix;

        char val[1600];
        char xform[1600];
        ZeroMemory(val, sizeof(val));
        ZeroMemory(xform, sizeof(xform));
        int ok = 0;
        const char *after_val = read_json_str(p, val, sizeof(val), &ok);
        if (!ok) {
            size_t rem = strlen(p);
            if (w + rem >= cap) rem = cap - 1 - w;
            memcpy(out + w, p, rem);
            w += rem;
            break;
        }

        if (val[0] == '\0') {
            xform[0] = '\0';
        } else if (protect) {
            if (!vf_secret_protect(val, xform, sizeof(xform))) {
                strncpy_s(xform, sizeof(xform), val, _TRUNCATE);
            }
        } else {
            if (!vf_secret_unprotect(val, xform, sizeof(xform))) {
                xform[0] = '\0';
            }
        }

        out[w++] = '"';
        w = append_json_escaped(xform, out, w, cap);
        if (w + 1 < cap) out[w++] = '"';

        SecureZeroMemory(val, sizeof(val));
        SecureZeroMemory(xform, sizeof(xform));
        r = after_val;
    }

    out[w] = '\0';
    return out;
}
