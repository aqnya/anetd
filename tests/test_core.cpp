#include "dns.hpp"
#include "rules.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

static std::vector<uint8_t> make_query(const std::string& host, uint16_t qtype = 1) {
    std::vector<uint8_t> q = {
        0x12, 0x34,  // ID
        0x01, 0x00,  // RD
        0x00, 0x01,  // QDCOUNT
        0x00, 0x00,  // ANCOUNT
        0x00, 0x00,  // NSCOUNT
        0x00, 0x00,  // ARCOUNT
    };
    size_t start = 0;
    while (start <= host.size()) {
        size_t dot = host.find('.', start);
        std::string label = host.substr(
            start, dot == std::string::npos ? std::string::npos : dot - start);
        q.push_back(static_cast<uint8_t>(label.size()));
        q.insert(q.end(), label.begin(), label.end());
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    q.push_back(0);
    q.push_back(static_cast<uint8_t>(qtype >> 8));
    q.push_back(static_cast<uint8_t>(qtype & 0xff));
    q.push_back(0);
    q.push_back(1);  // QCLASS IN
    return q;
}

static void test_rule_parsing() {
    using dnsproto::base64_decode;
    assert(extract_domain_from_rule("||example.com^") == "example.com");
    assert(extract_domain_from_rule("||ads.example.com^") == "ads.example.com");
    assert(extract_domain_from_rule("||example.com.^") == "example.com");
    assert(extract_domain_from_rule("||example.com^$domain=~foo.com") == "example.com");
    assert(extract_domain_from_rule("||*.wildcard.domain.xyz^") == "wildcard.domain.xyz");
    assert(extract_domain_from_rule("||*two-gun.pages.dev^") == "two-gun.pages.dev");
    assert(extract_domain_from_rule("||EXAmple.COM^") == "example.com");
    assert(!extract_domain_from_rule("##.banner").has_value());
    assert(!extract_domain_from_rule("$generichide").has_value());
    assert(!extract_domain_from_rule("||example.com/path/to/ad").has_value());
    assert(!extract_domain_from_rule("||*^").has_value());

    RuleSet empty;
    assert(!empty.is_blocked("example.com"));

    RuleSet rs = RuleSet::from_lines({
        "[Adblock Plus 2.0]",
        "! comment",
        "||evil.com^",
        "||doubleclick.net^",
        "@@||good.evil.com^",
        "||*.wildcard.xyz^",
        "@@||allow.example.com^",
        "||allow.example.com^",
        "##.cosmetic",
    });
    assert(rs.is_blocked("evil.com"));
    assert(rs.is_blocked("EVIL.com"));
    assert(rs.is_blocked("ads.evil.com"));
    assert(!rs.is_blocked("good.evil.com"));
    assert(!rs.is_blocked("x.good.evil.com"));
    assert(rs.is_blocked("stats.doubleclick.net"));
    assert(!rs.is_blocked("notevil.com"));
    assert(rs.is_blocked("sub.wildcard.xyz"));
    assert(!rs.is_blocked("allow.example.com"));
    assert(rs.is_blocked("anything.else") == false);

    RuleSet override_rs = RuleSet::from_lines({"||evil.com^", "@@||evil.com^"});
    assert(!override_rs.is_blocked("evil.com"));
    assert(!override_rs.is_blocked("ads.evil.com"));
    assert(override_rs.block_count() == 0);

    // Scoped exceptions ($domain=..., $image, ...) cannot be evaluated at the
    // DNS layer and must not turn into global allow rules.
    RuleSet scoped = RuleSet::from_lines({
        "||ad.com^",
        "@@||ad.com^$domain=site.com",
        "@@||ad.com^$image,domain=site.com",
    });
    assert(scoped.is_blocked("ad.com"));
    assert(scoped.is_blocked("x.ad.com"));
    assert(scoped.allow_count() == 0);

    auto decoded = base64_decode("aGVsbG8=");
    assert(decoded.has_value());
    const std::string hello(decoded->begin(), decoded->end());
    assert(hello == "hello");
    assert(base64_decode("aGVsbG8").has_value());  // unpadded
    assert(!base64_decode("a$b").has_value());
    assert(!base64_decode("a").has_value());
}

static void test_dns_wire() {
    auto q = make_query("ads.example.com");
    auto name = dnsproto::parse_query_name(q);
    assert(name.has_value() && *name == "ads.example.com");

    auto nx = dnsproto::make_nxdomain_response(q);
    assert(nx.has_value());
    assert(nx->size() == q.size());
    assert(((*nx)[2] & 0x80) != 0);      // QR
    assert(((*nx)[3] & 0x0f) == 3);      // NXDOMAIN
    assert((*nx)[6] == 0 && (*nx)[7] == 0);  // ANCOUNT = 0

    std::vector<uint8_t> truncated = q;
    truncated.resize(8);
    assert(!dnsproto::make_nxdomain_response(truncated).has_value());
    assert(!dnsproto::parse_query_name(truncated).has_value());

    auto failed = dnsproto::build_addrinfo_failed();
    assert(failed.size() == 8);
    assert(failed[0] == '4' && failed[1] == '0' && failed[2] == '1' && failed[3] == 0);
    assert(failed[4] == 0xFF && failed[5] == 0xFF && failed[6] == 0xFF && failed[7] == 0xFE);

    auto raw = dnsproto::build_raw_block_reply(q);
    assert(raw.size() == 8 + nx->size());
    assert(raw[0] == 0 && raw[1] == 0 && raw[2] == 0 && raw[3] == 3);  // rcode NXDOMAIN
    int32_t len = (raw[4] << 24) | (raw[5] << 16) | (raw[6] << 8) | raw[7];
    assert(static_cast<size_t>(len) == nx->size());
    assert(raw[8 + 2] == nx->at(2) && (raw[8 + 3] & 0x0f) == 3);       // embedded packet

    std::vector<uint8_t> bad_query = {0x00, 0x01};
    auto err = dnsproto::build_raw_block_reply(bad_query);
    assert(err.size() == 4);
    assert(err[0] == 0xFF && err[1] == 0xFF && err[2] == 0xFF && err[3] == 0x91);  // -111
}

int main() {
    test_rule_parsing();
    test_dns_wire();
    std::puts("all tests passed");
    return 0;
}
