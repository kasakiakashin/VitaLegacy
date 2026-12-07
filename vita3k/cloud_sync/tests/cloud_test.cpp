// VitaLegacy - cloud save helper checks (adhoc, not part of the normal build)
#include "../src/common.h"

#include <yaml-cpp/yaml.h>

#include <cstdio>

using namespace cloud;

static int failures = 0;
static void check(bool ok, const char *what) {
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

int main() {
    // RFC 7636 appendix B
    check(make_code_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM", "PKCE S256 challenge");
    check(md5_hex("abc") == "900150983cd24fb0d6963f7d28e17f72", "md5");
    check(format_rfc3339(parse_rfc3339("2026-05-01T12:34:56.000Z")) == "2026-05-01T12:34:56.000Z", "rfc3339 round trip");
    check(query_param("GET /?state=a%2Fb&code=4%2F0Ab HTTP/1.1", "code") == "4/0Ab", "query param");
    YAML::Node root;
    check(json_parse("{\n \"files\": [\n  {\"id\": \"1AbC\", \"name\": \"sce_sys/param.sfo\", \"parents\": [\"0XyZ\"], \"md5Checksum\": \"00ff\"}\n ],\n \"expires_in\": 3599\n}", root)
            && json_str(root["files"][0], "name") == "sce_sys/param.sfo" && json_int(root, "expires_in", 0) == 3599,
        "json parse");
    // A real HTTPS call: Google answers a bad refresh token with a JSON error
    const HttpResult r = http_request("POST", "https://oauth2.googleapis.com/token", { "Content-Type: application/x-www-form-urlencoded" },
        "client_id=x&client_secret=y&refresh_token=z&grant_type=refresh_token", nullptr);
    YAML::Node err;
    std::printf("      HTTP %ld %s\n", r.code, r.error.c_str());
    check(r.code >= 400 && json_parse(r.body, err) && !json_str(err, "error").empty(), "https + json error from Google");
    return failures;
}
