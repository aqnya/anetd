#include "dns.hpp"

#include <cerrno>

namespace dnsproto {

void append_be32(std::vector<uint8_t>& out, int32_t value) {
    uint32_t u = static_cast<uint32_t>(value);
    out.push_back(static_cast<uint8_t>(u >> 24));
    out.push_back(static_cast<uint8_t>(u >> 16));
    out.push_back(static_cast<uint8_t>(u >> 8));
    out.push_back(static_cast<uint8_t>(u));
}

static int b64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::optional<std::vector<uint8_t>> base64_decode(const std::string& text) {
    std::vector<uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    bool padded = false;

    for (unsigned char c : text) {
        if (c == '=') {
            padded = true;
            continue;
        }
        if (padded) return std::nullopt;
        int v = b64_value(c);
        if (v < 0) return std::nullopt;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    if (bits == 6) return std::nullopt;  // impossible base64 length
    return out;
}

std::optional<std::string> parse_query_name(const std::vector<uint8_t>& packet) {
    if (packet.size() < 12) return std::nullopt;
    size_t pos = 12;
    std::string name;
    bool first = true;
    while (true) {
        if (pos >= packet.size()) return std::nullopt;
        uint8_t len = packet[pos];
        if (len == 0) break;
        if (len & 0xC0) return std::nullopt;
        pos += 1;
        if (pos + len > packet.size()) return std::nullopt;
        if (!first) name.push_back('.');
        name.append(reinterpret_cast<const char*>(packet.data() + pos), len);
        first = false;
        pos += len;
    }
    return name;
}

std::optional<std::vector<uint8_t>> make_nxdomain_response(const std::vector<uint8_t>& query) {
    if (query.size() < 12) return std::nullopt;

    std::vector<uint8_t> ans(query.begin(), query.begin() + 12);
    ans[2] = static_cast<uint8_t>(0x80 | (query[2] & 0x01));  // QR=1, keep RD
    ans[3] = 0x83;                                            // RA=1, RCODE=NXDOMAIN
    for (size_t i = 6; i < 12; ++i) ans[i] = 0;               // AN/NS/ARCOUNT = 0

    size_t pos = 12;
    while (true) {
        if (pos >= query.size()) return std::nullopt;
        uint8_t len = query[pos];
        if (len == 0) {
            pos += 1;
            break;
        }
        if (len & 0xC0) return std::nullopt;
        pos += 1 + len;
    }
    if (pos + 4 > query.size()) return std::nullopt;  // QTYPE + QCLASS
    ans.insert(ans.end(), query.begin() + 12, query.begin() + static_cast<long>(pos + 4));
    return ans;
}

std::vector<uint8_t> status_bytes(int code) {
    return {
        static_cast<uint8_t>('0' + (code / 100) % 10),
        static_cast<uint8_t>('0' + (code / 10) % 10),
        static_cast<uint8_t>('0' + code % 10),
        0,
    };
}

std::vector<uint8_t> build_addrinfo_failed() {
    std::vector<uint8_t> out = status_bytes(kStatusOperationFailed);
    append_be32(out, kEaiNoname);
    return out;
}

std::vector<uint8_t> build_raw_block_reply(const std::vector<uint8_t>& query) {
    std::vector<uint8_t> out;
    auto nx = make_nxdomain_response(query);
    if (!nx) {
        append_be32(out, -ECONNREFUSED);
        return out;
    }
    append_be32(out, 3);  // DNS RCODE NXDOMAIN
    append_be32(out, static_cast<int32_t>(nx->size()));
    out.insert(out.end(), nx->begin(), nx->end());
    return out;
}

}  // namespace dnsproto
