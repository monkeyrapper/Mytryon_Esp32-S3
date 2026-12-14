#include "provision.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct provision_request result;
static int parse(const char *text) { return provision_parse(text, strlen(text), &result); }
int main(void)
{
    assert(!parse("action=connect&ssid=home+wifi&password=pa%22%5C%26%2B%25ss&security=wpa2"));
    assert(!strcmp(result.credentials.ssid, "home wifi"));
    assert(!strcmp(result.credentials.password, "pa\"\\&+%ss"));
    assert(!result.forget && wifi_credentials_valid(&result.credentials));
    assert(!parse("action=connect&ssid=%E5%AE%B6%E7%94%A8&password=12345678&security=wpa2"));
    assert(!strcmp(result.credentials.ssid, "\xe5\xae\xb6\xe7\x94\xa8"));
    assert(!parse("action=connect&ssid=open&password=&security=open"));
    assert(!result.credentials.security && !result.credentials.password[0]);
    assert(!parse("action=forget") && result.forget);
    const char *invalid[] = {
        "", "{}", "action=connect", "action=forget&ssid=x", "action=forget&action=forget",
        "action=forget&", "action=forget&&", "action=connect&ssid=x&password=1234567&security=wpa2",
        "action=connect&ssid=&password=12345678&security=wpa2",
        "action=connect&ssid=123456789012345678901234567890123&password=12345678&security=wpa2",
        "action=connect&ssid=%00hidden&password=12345678&security=wpa2",
        "action=connect&ssid=%ZZ&password=12345678&security=wpa2",
        "action=connect&ssid=%2&password=12345678&security=wpa2",
        "action=connect&ssid=%0A&password=12345678&security=wpa2",
        "action=connect&ssid=x&password=12345678&security=wep",
        "action=connect&ssid=x&password=12345678&security=open",
        "action=connect&ssid=x&password=12345678&security=wpa2&ssid=y",
        "action=connect&ssid=x&password=12345678&security=wpa2&unknown=1",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) assert(parse(invalid[i]) < 0);
    struct wifi_credentials c = {.version = 1, .security = 1};
    memset(c.ssid, 's', 32); memset(c.password, 'p', 63);
    assert(wifi_credentials_valid(&c));
    c.password[63] = 'p'; assert(!wifi_credentials_valid(&c));
    c.password[63] = 0; c.ssid[32] = 's'; assert(!wifi_credentials_valid(&c));
    const char *valid = "action=connect&ssid=wifi&password=12345678&security=wpa2";
    for (size_t n = 0; n < strlen(valid); ++n) assert(provision_parse(valid, n, &result) < 0);
    puts("PASS provisioning decoder: escaping, UTF-8, bounds, duplicate fields, malformed input, truncation");
    return 0;
}
