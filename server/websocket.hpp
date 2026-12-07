// Minimal RFC 6455 WebSocket support: handshake (SHA-1 + base64) and framing.
// Dependency-free; just enough for a browser client.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ws {

// ----------------------------------------------------------------- SHA-1

inline std::array<std::uint8_t, 20> sha1(std::string_view data) {
    std::uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    auto rol = [](std::uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };

    std::vector<std::uint8_t> msg(data.begin(), data.end());
    const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<std::uint8_t>(bit_len >> (8 * i)));

    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t* b = &msg[chunk + 4 * i];
            w[i] = (std::uint32_t(b[0]) << 24) | (std::uint32_t(b[1]) << 16) | (std::uint32_t(b[2]) << 8) | b[3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
            const std::uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    std::array<std::uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i)
        for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<std::uint8_t>(h[i] >> (24 - 8 * j));
    return out;
}

inline std::string base64(const std::uint8_t* data, std::size_t n) {
    static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (std::size_t i = 0; i < n; i += 3) {
        std::uint32_t v = std::uint32_t(data[i]) << 16;
        if (i + 1 < n) v |= std::uint32_t(data[i + 1]) << 8;
        if (i + 2 < n) v |= data[i + 2];
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        out += i + 2 < n ? tbl[v & 63] : '=';
    }
    return out;
}

// Sec-WebSocket-Accept value for a client's Sec-WebSocket-Key.
inline std::string accept_key(std::string_view client_key) {
    std::string s(client_key);
    s += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const auto digest = sha1(s);
    return base64(digest.data(), digest.size());
}

// ----------------------------------------------------------------- frames

enum Opcode : std::uint8_t {
    kContinuation = 0x0,
    kText         = 0x1,
    kBinary       = 0x2,
    kClose        = 0x8,
    kPing         = 0x9,
    kPong         = 0xA,
};

struct FrameHeader {
    bool          fin = false;
    std::uint8_t  opcode = 0;
    bool          masked = false;
    std::uint8_t  mask[4] = {0, 0, 0, 0};
    std::size_t   header_len = 0;
    std::uint64_t payload_len = 0;
};

enum class Parse { Ok, Incomplete, Error };

// Parse a frame header at [p, p+n). Rejects payloads above max_payload and
// frames with reserved bits set.
inline Parse parse_header(const std::uint8_t* p, std::size_t n, FrameHeader& h, std::uint64_t max_payload) {
    if (n < 2) return Parse::Incomplete;
    if (p[0] & 0x70) return Parse::Error;  // RSV1-3: no extensions negotiated
    h.fin = (p[0] & 0x80) != 0;
    h.opcode = p[0] & 0x0F;
    h.masked = (p[1] & 0x80) != 0;
    std::uint64_t len = p[1] & 0x7F;
    std::size_t off = 2;
    if (len == 126) {
        if (n < 4) return Parse::Incomplete;
        len = (std::uint64_t(p[2]) << 8) | p[3];
        off = 4;
    } else if (len == 127) {
        if (n < 10) return Parse::Incomplete;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
        off = 10;
    }
    if (h.masked) {
        if (n < off + 4) return Parse::Incomplete;
        for (int i = 0; i < 4; ++i) h.mask[i] = p[off + i];
        off += 4;
    }
    if (len > max_payload) return Parse::Error;
    if (h.opcode >= kClose && (len > 125 || !h.fin)) return Parse::Error;  // control frame rules
    h.header_len = off;
    h.payload_len = len;
    return Parse::Ok;
}

inline void unmask(std::uint8_t* data, std::size_t n, const std::uint8_t mask[4]) {
    for (std::size_t i = 0; i < n; ++i) data[i] ^= mask[i & 3];
}

// Append an unmasked (server -> client) frame.
inline void write_frame(std::vector<std::uint8_t>& out, Opcode op, const std::uint8_t* data, std::size_t n) {
    out.push_back(static_cast<std::uint8_t>(0x80 | op));
    if (n < 126) {
        out.push_back(static_cast<std::uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out.push_back(126);
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    } else {
        out.push_back(127);
        for (int i = 7; i >= 0; --i) out.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(n) >> (8 * i)));
    }
    out.insert(out.end(), data, data + n);
}

// Append a masked (client -> server) frame; used by tests and tools.
inline void write_masked_frame(std::vector<std::uint8_t>& out, Opcode op, const std::uint8_t* data, std::size_t n,
                               const std::uint8_t mask[4]) {
    const std::size_t start = out.size();
    write_frame(out, op, data, n);
    out[start + 1] |= 0x80;
    const std::size_t payload_at = out.size() - n;
    out.insert(out.begin() + static_cast<std::ptrdiff_t>(payload_at), mask, mask + 4);
    unmask(out.data() + payload_at + 4, n, mask);
}

}  // namespace ws
