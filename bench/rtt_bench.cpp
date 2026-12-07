// Order round-trip latency over a real socket: send one order (or cancel) as a
// WebSocket binary frame, block until its ACK (or CANCELLED) arrives, repeat.
// Covers both network stacks, the server's event loop, decoding, matching and
// encoding; there is no browser involved.
//
//   lob_rtt_bench <port> [iterations]     needs a running: lob_server --no-sim
// bench/rtt.mjs starts the servers and compares blocking with busy polling.
#include "net.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "protocol.hpp"
#include "websocket.hpp"

namespace {

using Clock = std::chrono::steady_clock;

class Client {
public:
    ~Client() { if (s_ != net::kInvalidSocket) net::close_socket(s_); }

    bool open(std::uint16_t port) {
        s_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s_ == net::kInvalidSocket) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (::connect(s_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return false;
        net::set_nodelay(s_);
        const std::string req =
            "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        if (!send_all(req.data(), req.size())) return false;
        static constexpr char kEnd[] = "\r\n\r\n";
        for (;;) {
            if (!receive()) return false;
            auto it = std::search(in_.begin(), in_.end(), kEnd, kEnd + 4);
            if (it == in_.end()) continue;
            if (std::string(in_.begin(), in_.begin() + 12) != "HTTP/1.1 101") return false;
            in_.erase(in_.begin(), it + 4);
            return wait_for(proto::kHello) != nullptr;
        }
    }

    bool send_msg(const std::vector<std::uint8_t>& msg) {
        static constexpr std::uint8_t kMask[4] = {0x11, 0x22, 0x33, 0x44};
        frame_.clear();
        ws::write_masked_frame(frame_, ws::kBinary, msg.data(), msg.size(), kMask);
        return send_all(reinterpret_cast<const char*>(frame_.data()), frame_.size());
    }

    // Blocks until a frame containing `type` arrives; returns that message
    // (valid until the next call), or nullptr if the connection failed.
    const std::uint8_t* wait_for(proto::Type type) {
        for (;;) {
            ws::FrameHeader h;
            for (;;) {
                const auto r = ws::parse_header(in_.data(), in_.size(), h, 1u << 24);
                if (r == ws::Parse::Error) return nullptr;
                if (r == ws::Parse::Ok && in_.size() >= h.header_len + h.payload_len) break;
                if (!receive()) return nullptr;
            }
            const auto begin = in_.begin() + static_cast<std::ptrdiff_t>(h.header_len);
            payload_.assign(begin, begin + static_cast<std::ptrdiff_t>(h.payload_len));
            in_.erase(in_.begin(), begin + static_cast<std::ptrdiff_t>(h.payload_len));
            for (std::size_t o = 0; o + proto::kHeaderSize <= payload_.size();) {
                const std::size_t len = proto::get_u16(&payload_[o + 2]);
                if (len < proto::kHeaderSize || o + len > payload_.size()) return nullptr;
                if (payload_[o] == type) return &payload_[o];
                if (payload_[o] == proto::kReject) return nullptr;
                o += len;
            }
        }
    }

private:
    bool send_all(const char* p, std::size_t n) {
        while (n) {
            const auto k = ::send(s_, p, static_cast<int>(n), 0);
            if (k <= 0) return false;
            p += k;
            n -= static_cast<std::size_t>(k);
        }
        return true;
    }
    bool receive() {
        char buf[16 * 1024];
        const auto n = ::recv(s_, buf, sizeof buf, 0);
        if (n <= 0) return false;
        in_.insert(in_.end(), buf, buf + n);
        return true;
    }

    net::socket_t             s_ = net::kInvalidSocket;
    std::vector<std::uint8_t> in_, payload_, frame_;
};

void report(const char* name, std::vector<double>& us) {
    std::sort(us.begin(), us.end());
    auto pct = [&](double q) { return us[static_cast<std::size_t>(q * static_cast<double>(us.size() - 1))]; };
    std::printf("%s p50 %.1f p99 %.1f p99.9 %.1f max %.1f us\n", name, pct(0.50), pct(0.99), pct(0.999), us.back());
}

}  // namespace

int main(int argc, char** argv) {
    const int port = argc > 1 ? std::atoi(argv[1]) : 0;
    const int iterations = argc > 2 ? std::atoi(argv[2]) : 20'000;
    if (port <= 0 || port > 65535 || iterations <= 0) {
        std::fprintf(stderr, "usage: lob_rtt_bench <port> [iterations]\n");
        return 2;
    }
    net::System sockets;
    Client c;
    if (!c.open(static_cast<std::uint16_t>(port))) {
        std::fprintf(stderr, "cannot connect to lob_server on port %d\n", port);
        return 1;
    }

    constexpr int kWarmup = 500;
    std::vector<double> add, cancel;
    std::vector<std::uint8_t> msg;
    auto us = [](Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); };
    for (int i = 0; i < iterations + kWarmup; ++i) {
        lob::NewOrder o;
        o.price = 5'000;  // rests: nothing to trade against
        o.qty = 1;
        o.tag = static_cast<std::uint64_t>(i) + 1;
        msg.clear();
        proto::encode_new_order(msg, o);
        const auto t0 = Clock::now();
        const std::uint8_t* ack = c.send_msg(msg) ? c.wait_for(proto::kAck) : nullptr;
        const auto t1 = Clock::now();
        if (!ack) { std::fprintf(stderr, "connection failed or order rejected\n"); return 1; }
        const lob::OrderId id = proto::get_u64(ack + 16);

        msg.clear();
        proto::encode_cancel(msg, id);
        const auto t2 = Clock::now();
        const bool ok = c.send_msg(msg) && c.wait_for(proto::kCancelled);
        const auto t3 = Clock::now();
        if (!ok) { std::fprintf(stderr, "connection failed or cancel rejected\n"); return 1; }
        if (i >= kWarmup) {
            add.push_back(us(t1 - t0));
            cancel.push_back(us(t3 - t2));
        }
    }
    report("ADD   ", add);
    report("CANCEL", cancel);
    return 0;
}
