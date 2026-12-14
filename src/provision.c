#include "provision.h"
#include <errno.h>
#include <string.h>
static size_t bounded_length(const char *text, size_t capacity)
{
    size_t n = 0;
    while (n < capacity && text[n]) n++;
    return n;
}
bool wifi_credentials_valid(const struct wifi_credentials *value)
{
    if (value->version != 1 || value->security > 1) return false;
    size_t ssid = bounded_length(value->ssid, sizeof(value->ssid));
    size_t password = bounded_length(value->password, sizeof(value->password));
    if (!ssid || ssid > 32 || password > 63) return false;
    for (size_t i = 0; i < ssid; ++i)
        if ((unsigned char)value->ssid[i] < 32 || value->ssid[i] == 127) return false;
    return value->security ? password >= 8 : password == 0;
}
static int hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int decode(const char *in, size_t length, char *out, size_t capacity)
{
    size_t used = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = in[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= length || hex(in[i + 1]) < 0 || hex(in[i + 2]) < 0) return -EINVAL;
            c = (hex(in[i + 1]) << 4) | hex(in[i + 2]);
            i += 2;
        }
        if (!c || c < 32 || c == 127 || used + 1 >= capacity) return -EINVAL;
        out[used++] = c;
    }
    out[used] = '\0';
    return 0;
}
int provision_parse(const char *body, size_t length, struct provision_request *out)
{
    if (!body || !length || !out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    char action[9] = {0}, security[6] = {0};
    unsigned int seen = 0;
    size_t offset = 0;
    while (offset < length) {
        const char *start = body + offset;
        const char *end = memchr(start, '&', length - offset);
        if (!end) end = body + length;
        const char *equal = memchr(start, '=', end - start);
        if (!equal) return -EINVAL;
        char name[12];
        if (decode(start, equal - start, name, sizeof(name))) return -EINVAL;
        char *dest; size_t capacity; unsigned int bit;
        if (!strcmp(name, "action")) { dest = action; capacity = sizeof(action); bit = 1; }
        else if (!strcmp(name, "ssid")) { dest = out->credentials.ssid; capacity = sizeof(out->credentials.ssid); bit = 2; }
        else if (!strcmp(name, "password")) { dest = out->credentials.password; capacity = sizeof(out->credentials.password); bit = 4; }
        else if (!strcmp(name, "security")) { dest = security; capacity = sizeof(security); bit = 8; }
        else return -EINVAL;
        if (seen & bit || decode(equal + 1, end - equal - 1, dest, capacity)) return -EINVAL;
        seen |= bit;
        offset = end - body + 1;
        if (end < body + length && offset == length) return -EINVAL;
    }
    if (!strcmp(action, "forget") && seen == 1) { out->forget = true; return 0; }
    if (strcmp(action, "connect") || seen != 15) return -EINVAL;
    out->credentials.version = 1;
    if (!strcmp(security, "wpa2")) out->credentials.security = 1;
    else if (strcmp(security, "open")) return -EINVAL;
    return wifi_credentials_valid(&out->credentials) ? 0 : -EINVAL;
}
