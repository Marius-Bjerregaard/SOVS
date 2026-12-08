#include <stdio.h>
#include <string.h>
#include "esp_app_desc.h"
#include "helper.h"

void util_hex(const uint8_t *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 0xF];
    }
    out[2 * len] = 0;
}

static int nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool util_unhex(const char *in, uint8_t *out, size_t len)
{
    if (strlen(in) != 2 * len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        int hi = nibble(in[2 * i]), lo = nibble(in[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

// Writes s as a JSON string body (without quotes), escaping what JSON needs.
static size_t json_str(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    for (; *s && n + 7 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            n += snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
    return n;
}

void util_status_json(char *buf, size_t len)
{
    static const char *states[] = { "idle", "busy", "done", "failed" };
    tgt_status_t st;
    target_get_status(&st);
    char msg[200];
    json_str(msg, sizeof(msg), st.message);

    size_t n = snprintf(buf, len,
        "{\"helper\":\"%s\",\"state\":\"%s\",\"percent\":%d,\"message\":\"%s\",\"flash_size\":%u,\"parts\":{",
        esp_app_get_description()->version, states[st.state], st.percent, msg, (unsigned)st.flash_size);
    for (int i = 0; i < PART_COUNT && n < len; i++) {
        part_info_t p;
        bool ok = store_get(i, &p);
        if (ok) {
            char sha[65], ver[80];
            util_hex(p.sha256, 32, sha);
            json_str(ver, sizeof(ver), p.version);
            n += snprintf(buf + n, len - n, "%s\"%s\":{\"offset\":%u,\"size\":%u,\"sha256\":\"%s\",\"version\":\"%s\"}",
                          i ? "," : "", store_part_name(i), (unsigned)p.target_offset, (unsigned)p.size, sha, ver);
        } else {
            n += snprintf(buf + n, len - n, "%s\"%s\":null", i ? "," : "", store_part_name(i));
        }
    }
    if (n < len) {
        snprintf(buf + n, len - n, "}}");
    }
}
