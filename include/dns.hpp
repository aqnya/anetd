#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dnsproto {

constexpr int kStatusQueryResult = 222;
constexpr int kStatusOperationFailed = 401;
constexpr int kEaiNoname = -2;
constexpr int kEaiSystem = -11;

void append_be32(std::vector<uint8_t>& out, int32_t value);

// Returns the dotted QNAME of a raw DNS query, or nullopt if malformed.
std::optional<std::string> parse_query_name(const std::vector<uint8_t>& packet);

// Builds an NXDOMAIN reply for the given raw query (question echoed, no records).
std::optional<std::vector<uint8_t>> make_nxdomain_response(const std::vector<uint8_t>& query);

// Standard base64 (padding optional); returns nullopt on invalid input.
std::optional<std::vector<uint8_t>> base64_decode(const std::string& text);

std::vector<uint8_t> status_bytes(int code);

// dnsproxyd "operation failed" reply for getaddrinfo/gethostbyname.
std::vector<uint8_t> build_addrinfo_failed();

// dnsproxyd raw DNS reply carrying a crafted NXDOMAIN packet for resnsend.
// Matches netd's actual wire format: be32(rcode), be32(len), then packet.
std::vector<uint8_t> build_raw_block_reply(const std::vector<uint8_t>& query);

}  // namespace dnsproto
