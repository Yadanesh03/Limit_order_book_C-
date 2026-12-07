// lob_server: matching engine + WebSocket gateway + static web UI.
//
//   * Single-threaded, poll()-driven event loop: no locks anywhere near the book.
//   * HTTP GET serves the browser UI from ./web; GET /ws upgrades to a
//     WebSocket carrying the binary protocol in protocol.hpp.
//   * Engine events are captured into a pre-reserved queue, then encoded into
//     per-connection batches; each batch goes out as ONE binary frame per loop
//     iteration (many small messages, few syscalls).
//   * Cancel-on-disconnect: a session's resting orders are pulled when it drops.
#include "net.hpp"  // must precede anything that might include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "event_queue.hpp"
#include "lob/order_book.hpp"
#include "lob/tsc_clock.hpp"
#include "protocol.hpp"
#include "simulator.hpp"
#include "websocket.hpp"

namespace fs = std::filesystem;
using SteadyClock = std::chrono::steady_clock;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

constexpr std::uint32_t kPriceDecimals   = 2;               // 1 tick = 0.01
constexpr std::size_t   kMaxHttpHeader   = 16 * 1024;
constexpr std::uint64_t kMaxWsPayload    = 1 << 20;
constexpr std::size_t   kMaxOutBacklog   = 32u << 20;       // drop clients this far behind
constexpr std::size_t   kRecentTrades    = 200;

struct Options {
    std::string   host = "127.0.0.1";
    std::uint16_t port = 8080;
    std::string   web_root;
    bool          sim = true;
    double        sim_rate = 40.0;  // simulated orders per second
    bool          busy_poll = false;  // never sleep in poll(): lower latency, one core at 100%
    lob::Price    min_price = 1;
    lob::Price    max_price = 200'000;
    lob::Price    start_price = 10'000;  // 100.00
};

struct Conn {
    enum class State { Http, WebSocket };

    net::socket_t             fd = net::kInvalidSocket;
    std::string               peer;
    State                     state = State::Http;
    std::vector<std::uint8_t> in;
    std::vector<std::uint8_t> out;
    std::size_t               out_off = 0;
    std::vector<std::uint8_t> batch;        // protocol messages pending for this tick
    std::vector<std::uint8_t> fragments;    // reassembly of fragmented WS messages
    std::uint8_t              frag_opcode = 0;
    lob::OwnerId              session = 0;
    bool                      close_after_flush = false;
    bool                      dead = false;

    [[nodiscard]] std::size_t backlog() const noexcept { return out.size() - out_off; }
};

struct HttpRequest {
    std::string method, path;
    std::unordered_map<std::string, std::string> headers;  // lower-cased keys
};

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r");
    return s.substr(b, e - b + 1);
}

bool parse_http(const std::string& head, HttpRequest& req) {
    std::istringstream is(head);
    std::string line;
    if (!std::getline(is, line)) return false;
    std::istringstream rl(line);
    std::string version;
    if (!(rl >> req.method >> req.path >> version)) return false;
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        req.headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    return true;
}

const char* content_type(const fs::path& p) {
    const std::string ext = lower(p.extension().string());
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js") return "text/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".json") return "application/json";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".png") return "image/png";
    return "application/octet-stream";
}

class Server {
public:
    using Book = lob::OrderBook<srv::EventQueue>;

    explicit Server(Options opt)
        : opt_(std::move(opt)),
          book_(lob::BookConfig{opt_.min_price, opt_.max_price, 1 << 16}, events_),
          sim_(*this, opt_.start_price) {
        scratch_.reserve(1 << 16);
    }

    // ---- gateway used by both the WebSocket clients and the simulator ----
    lob::OrderId submit(const lob::NewOrder& r) {
        const auto t0 = lob::TscClock::ticks();
        const lob::OrderId id = book_.submit(r);
        record_latency(lob::TscClock::ticks() - t0);
        dispatch();
        return id;
    }
    bool cancel(lob::OrderId id, lob::OwnerId who) {
        const auto t0 = lob::TscClock::ticks();
        const bool ok = book_.cancel(id, who);
        record_latency(lob::TscClock::ticks() - t0);
        dispatch();
        return ok;
    }
    bool replace(lob::OrderId id, lob::OwnerId who, lob::Price p, lob::Qty q) {
        const auto t0 = lob::TscClock::ticks();
        const bool ok = book_.replace(id, who, p, q);
        record_latency(lob::TscClock::ticks() - t0);
        dispatch();
        return ok;
    }
    [[nodiscard]] const Book& book() const noexcept { return book_; }

    int run() {
        listener_ = net::listen_tcp(opt_.host, opt_.port);
        if (listener_ == net::kInvalidSocket) {
            std::fprintf(stderr, "error: cannot listen on %s:%u (error %d). Is the port in use?\n", opt_.host.c_str(),
                         opt_.port, net::last_error());
            return 1;
        }
        std::printf("lob_server listening on http://%s:%u  (web root: %s)\n", opt_.host.c_str(), opt_.port,
                    opt_.web_root.c_str());
        std::printf("tick clock: %.3f ns/tick; simulator: %s", tsc_.ns_per_tick(), opt_.sim ? "on" : "off");
        if (opt_.sim) std::printf(" (%.0f orders/s)", opt_.sim_rate);
        std::printf("; polling: %s\npress Ctrl+C to stop\n", opt_.busy_poll ? "busy (uses a full CPU core)" : "blocking");
        std::fflush(stdout);

        if (opt_.sim) sim_.seed_book();

        auto last = SteadyClock::now();
        auto next_stats = last + std::chrono::seconds(1);
        double sim_budget = 0;
        std::vector<net::pollfd_t> fds;

        while (!g_stop) {
            fds.clear();
            fds.push_back(net::pollfd_t{listener_, POLLIN, 0});
            for (auto& c : conns_) {
                short ev = POLLIN;
                if (c->backlog()) ev |= POLLOUT;
                fds.push_back(net::pollfd_t{c->fd, ev, 0});
            }
            const std::size_t polled = conns_.size();
            // Blocking: the OS wakes us when data arrives, which costs a scheduler wake-up
            // per idle round trip. Busy: a zero timeout keeps this thread running instead.
            const int timeout_ms = opt_.busy_poll ? 0 : opt_.sim ? 5 : 50;
            const int rc = net::poll_fds(fds.data(), fds.size(), timeout_ms);
            if (rc < 0 && !net::would_block()) {
                std::fprintf(stderr, "poll failed: %d\n", net::last_error());
                break;
            }

            if (fds[0].revents & POLLIN) accept_all();
            for (std::size_t i = 0; i < polled; ++i) {
                Conn& c = *conns_[i];
                const short re = fds[i + 1].revents;
                if (re & (POLLIN | POLLHUP | POLLERR)) on_readable(c);
                if ((re & POLLNVAL) != 0) c.dead = true;
                if (!c.dead && (re & POLLOUT)) flush_socket(c);
            }

            const auto now = SteadyClock::now();
            if (opt_.sim) {
                sim_budget += opt_.sim_rate * std::chrono::duration<double>(now - last).count();
                sim_budget = std::min(sim_budget, opt_.sim_rate * 0.25 + 1);
                while (sim_budget >= 1.0) {
                    sim_.step();
                    sim_budget -= 1.0;
                }
            }
            last = now;

            if (now >= next_stats) {
                broadcast_stats();
                next_stats = now + std::chrono::seconds(1);
            }

            reap();
            for (auto& c : conns_) {
                flush_batch(*c);
                if (c->backlog()) flush_socket(*c);
            }
        }

        std::printf("\nshutting down: %llu orders accepted, %llu trades\n",
                    static_cast<unsigned long long>(book_.stats().accepted),
                    static_cast<unsigned long long>(book_.stats().trades));
        for (auto& c : conns_) net::close_socket(c->fd);
        net::close_socket(listener_);
        return 0;
    }

private:
    // ------------------------------------------------------------ connections

    void accept_all() {
        for (;;) {
            sockaddr_in addr{};
#ifdef _WIN32
            int len = sizeof(addr);
#else
            socklen_t len = sizeof(addr);
#endif
            net::socket_t s = ::accept(listener_, reinterpret_cast<sockaddr*>(&addr), &len);
            if (s == net::kInvalidSocket) return;
            net::set_nonblocking(s);
            net::set_nodelay(s);
            auto c = std::make_unique<Conn>();
            c->fd = s;
            c->peer = net::peer_name(addr);
            conns_.push_back(std::move(c));
        }
    }

    void on_readable(Conn& c) {
        std::array<char, 64 * 1024> buf;
        for (;;) {
            const auto n = ::recv(c.fd, buf.data(), static_cast<int>(buf.size()), 0);
            if (n > 0) {
                c.in.insert(c.in.end(), buf.data(), buf.data() + n);
                if (c.in.size() > 4 * kMaxWsPayload) { c.dead = true; return; }
                continue;
            }
            if (n == 0 || !net::would_block()) c.dead = true;  // EOF or hard error
            break;
        }
        if (!c.in.empty()) process_input(c);
    }

    void process_input(Conn& c) {
        if (c.state == Conn::State::Http) {
            static constexpr char kEnd[] = "\r\n\r\n";
            auto it = std::search(c.in.begin(), c.in.end(), kEnd, kEnd + 4);
            if (it == c.in.end()) {
                if (c.in.size() > kMaxHttpHeader) c.dead = true;
                return;
            }
            const std::string head(c.in.begin(), it + 4);
            c.in.erase(c.in.begin(), it + 4);
            handle_http(c, head);
            if (c.state != Conn::State::WebSocket || c.in.empty()) return;
        }

        std::size_t off = 0;
        while (!c.dead && !c.close_after_flush) {
            ws::FrameHeader h;
            const auto r = ws::parse_header(c.in.data() + off, c.in.size() - off, h, kMaxWsPayload);
            if (r == ws::Parse::Incomplete) break;
            if (r == ws::Parse::Error || !h.masked) {  // clients MUST mask (RFC 6455 5.1)
                close_ws(c, 1002);
                break;
            }
            const std::size_t total = h.header_len + static_cast<std::size_t>(h.payload_len);
            if (c.in.size() - off < total) break;
            std::uint8_t* payload = c.in.data() + off + h.header_len;
            const std::size_t n = static_cast<std::size_t>(h.payload_len);
            ws::unmask(payload, n, h.mask);
            handle_frame(c, h, payload, n);
            off += total;
        }
        c.in.erase(c.in.begin(), c.in.begin() + static_cast<std::ptrdiff_t>(std::min(off, c.in.size())));
    }

    void handle_http(Conn& c, const std::string& head) {
        HttpRequest req;
        if (!parse_http(head, req)) return http_error(c, 400, "Bad Request");
        if (req.method != "GET") return http_error(c, 405, "Method Not Allowed");

        std::string path = req.path.substr(0, req.path.find('?'));
        if (path == "/ws") return upgrade(c, req);
        if (path == "/") path = "/index.html";

        const bool safe = path.size() > 1 && path.find("..") == std::string::npos &&
                          std::all_of(path.begin(), path.end(), [](unsigned char ch) {
                              return std::isalnum(ch) || ch == '/' || ch == '.' || ch == '-' || ch == '_';
                          });
        if (!safe) return http_error(c, 404, "Not Found");

        const fs::path file = fs::path(opt_.web_root) / fs::path(path.substr(1));
        std::ifstream f(file, std::ios::binary);
        if (!f) return http_error(c, 404, "Not Found");
        const std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: ";
        resp += content_type(file);
        resp += "\r\nContent-Length: " + std::to_string(body.size());
        resp += "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
        resp += body;
        queue_raw(c, resp);
        c.close_after_flush = true;
    }

    void http_error(Conn& c, int code, const char* text) {
        const std::string body = std::to_string(code) + " " + text + "\n";
        queue_raw(c, "HTTP/1.1 " + std::to_string(code) + " " + text +
                         "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
                         "\r\nConnection: close\r\n\r\n" + body);
        c.close_after_flush = true;
    }

    void upgrade(Conn& c, const HttpRequest& req) {
        auto hdr = [&](const char* k) {
            auto it = req.headers.find(k);
            return it == req.headers.end() ? std::string() : it->second;
        };
        const std::string key = hdr("sec-websocket-key");
        if (lower(hdr("upgrade")) != "websocket" || lower(hdr("connection")).find("upgrade") == std::string::npos ||
            key.empty() || hdr("sec-websocket-version") != "13")
            return http_error(c, 400, "Bad Request");

        // Block cross-site WebSocket hijacking: a browser page from another
        // origin must not be able to trade on this server.
        const std::string origin = hdr("origin");
        if (!origin.empty() && lower(origin) != "http://" + lower(hdr("host")))
            return http_error(c, 403, "Forbidden");

        queue_raw(c, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: " + ws::accept_key(key) + "\r\n\r\n");
        c.state = Conn::State::WebSocket;
        c.session = next_session_++;
        sessions_[c.session] = &c;
        std::printf("[session %u] connected from %s\n", c.session, c.peer.c_str());
        std::fflush(stdout);

        const auto& cfg = book_.config();
        proto::encode_hello(c.batch, c.session, cfg.min_price, cfg.max_price, kPriceDecimals);
        send_snapshot(c);
        const auto& recent = recent_trades_;
        for (std::size_t i = 0; i < recent.size(); ++i) {
            const auto& t = recent[(recent_head_ + i) % recent.size()];
            proto::encode_trade(c.batch, t.id, t.price, t.qty, t.aggressor, t.ts_ns);
        }
        proto::encode_stats(c.batch, last_stats_);
    }

    void send_snapshot(Conn& c) {
        for (lob::Side s : {lob::Side::Buy, lob::Side::Sell}) {
            const auto levels = book_.depth(s, proto::kMaxSnapshotLevels);
            proto::encode_snapshot(c.batch, s, levels);
        }
    }

    void handle_frame(Conn& c, const ws::FrameHeader& h, const std::uint8_t* p, std::size_t n) {
        switch (h.opcode) {
            case ws::kPing:
                ws::write_frame(c.out, ws::kPong, p, n);
                return;
            case ws::kPong:
                return;
            case ws::kClose:
                ws::write_frame(c.out, ws::kClose, p, n >= 2 ? 2 : 0);
                c.close_after_flush = true;
                return;
            case ws::kText:
            case ws::kBinary:
                if (!c.fragments.empty()) return close_ws(c, 1002);
                if (h.fin) return handle_message(c, h.opcode, p, n);
                c.frag_opcode = h.opcode;
                c.fragments.assign(p, p + n);
                return;
            case ws::kContinuation:
                if (c.fragments.empty() && c.frag_opcode == 0) return close_ws(c, 1002);
                c.fragments.insert(c.fragments.end(), p, p + n);
                if (c.fragments.size() > kMaxWsPayload) return close_ws(c, 1009);
                if (h.fin) {
                    std::vector<std::uint8_t> msg;
                    msg.swap(c.fragments);
                    const std::uint8_t op = c.frag_opcode;
                    c.frag_opcode = 0;
                    handle_message(c, op, msg.data(), msg.size());
                }
                return;
            default:
                return close_ws(c, 1002);
        }
    }

    void handle_message(Conn& c, std::uint8_t opcode, const std::uint8_t* p, std::size_t n) {
        if (opcode != ws::kBinary) return close_ws(c, 1003);  // binary protocol only
        std::size_t off = 0;
        while (off < n) {
            proto::ClientMsg m;
            std::size_t used = 0;
            if (proto::decode_client(p + off, n - off, m, used) != proto::Decode::Ok) return close_ws(c, 1002);
            off += used;
            switch (m.type) {
                case proto::kNewOrder:
                    m.order.owner = c.session;
                    submit(m.order);
                    break;
                case proto::kCancel:
                    cancel(m.id, c.session);
                    break;
                case proto::kReplace:
                    replace(m.id, c.session, m.price, m.qty);
                    break;
                case proto::kSnapshotReq:
                    send_snapshot(c);
                    break;
                default:
                    break;
            }
        }
    }

    void close_ws(Conn& c, std::uint16_t code) {
        const std::uint8_t payload[2] = {static_cast<std::uint8_t>(code >> 8), static_cast<std::uint8_t>(code)};
        flush_batch(c);
        ws::write_frame(c.out, ws::kClose, payload, 2);
        c.close_after_flush = true;
    }

    void queue_raw(Conn& c, const std::string& s) { c.out.insert(c.out.end(), s.begin(), s.end()); }

    void flush_batch(Conn& c) {
        if (c.batch.empty() || c.dead) return;
        ws::write_frame(c.out, ws::kBinary, c.batch.data(), c.batch.size());
        c.batch.clear();
        if (c.backlog() > kMaxOutBacklog) {
            std::printf("[session %u] dropped: too slow (backlog %zu bytes)\n", c.session, c.backlog());
            c.dead = true;
        }
    }

    void flush_socket(Conn& c) {
        while (c.out_off < c.out.size()) {
            const auto n = ::send(c.fd, reinterpret_cast<const char*>(c.out.data() + c.out_off),
                                  static_cast<int>(std::min<std::size_t>(c.out.size() - c.out_off, 1 << 20)), 0);
            if (n > 0) {
                c.out_off += static_cast<std::size_t>(n);
                bytes_out_ += static_cast<std::uint64_t>(n);
                continue;
            }
            if (!net::would_block()) c.dead = true;
            break;
        }
        if (c.out_off == c.out.size()) {
            c.out.clear();
            c.out_off = 0;
        } else if (c.out_off > (1u << 20)) {
            c.out.erase(c.out.begin(), c.out.begin() + static_cast<std::ptrdiff_t>(c.out_off));
            c.out_off = 0;
        }
    }

    void reap() {
        for (std::size_t i = 0; i < conns_.size();) {
            Conn& c = *conns_[i];
            const bool done = c.dead || (c.close_after_flush && c.backlog() == 0 && c.batch.empty());
            if (!done) { ++i; continue; }
            c.dead = true;
            net::close_socket(c.fd);
            if (c.session) {
                sessions_.erase(c.session);
                const auto t0 = lob::TscClock::ticks();
                const std::size_t n = book_.cancel_all(c.session, lob::CancelReason::Disconnect);
                record_latency(lob::TscClock::ticks() - t0);
                dispatch();
                std::printf("[session %u] disconnected; cancelled %zu resting order(s)\n", c.session, n);
                std::fflush(stdout);
            }
            conns_.erase(conns_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    // ------------------------------------------------------- event fan-out

    template <class F>
    void to_owner(lob::OwnerId owner, F&& encode) {
        if (owner == srv::kSimOwner) return;
        auto it = sessions_.find(owner);
        if (it == sessions_.end() || it->second->dead) return;
        encode(it->second->batch);
        ++msgs_out_;
    }

    template <class F>
    void broadcast(F&& encode) {
        scratch_.clear();
        encode(scratch_);
        for (auto& c : conns_) {
            if (c->state != Conn::State::WebSocket || c->dead) continue;
            c->batch.insert(c->batch.end(), scratch_.begin(), scratch_.end());
            ++msgs_out_;
        }
    }

    // Drain engine events into protocol messages.
    void dispatch() {
        using srv::EvKind;
        for (const srv::Event& e : events_.events()) {
            switch (e.kind) {
                case EvKind::Accept:
                    to_owner(e.order.owner, [&](auto& b) { proto::encode_ack(b, e.order); });
                    break;
                case EvKind::Reject:
                    to_owner(e.owner, [&](auto& b) {
                        proto::encode_reject(b, e.tag, e.id, static_cast<lob::RejectReason>(e.reason));
                    });
                    break;
                case EvKind::Trade: {
                    const auto ts = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count());
                    to_owner(e.owner, [&](auto& b) {
                        proto::encode_fill(b, e.id, lob::opposite(e.side), proto::kMaker, e.price, e.qty, e.leaves, e.trade_id);
                    });
                    to_owner(e.owner2, [&](auto& b) {
                        proto::encode_fill(b, e.id2, e.side, proto::kTaker, e.price, e.qty, e.leaves2, e.trade_id);
                    });
                    broadcast([&](auto& b) { proto::encode_trade(b, e.trade_id, e.price, e.qty, e.side, ts); });
                    remember_trade({e.trade_id, e.price, e.qty, e.side, ts});
                    break;
                }
                case EvKind::Cancel:
                    to_owner(e.owner, [&](auto& b) {
                        proto::encode_cancelled(b, e.id, e.qty, static_cast<lob::CancelReason>(e.reason));
                    });
                    break;
                case EvKind::Replace:
                    to_owner(e.owner, [&](auto& b) { proto::encode_replaced(b, e.id, e.side, e.price, e.qty); });
                    break;
                case EvKind::Level:
                    broadcast([&](auto& b) { proto::encode_level(b, e.side, e.price, e.total, e.count); });
                    break;
            }
        }
        events_.clear();
    }

    struct TradeRec {
        lob::TradeId  id;
        lob::Price    price;
        lob::Qty      qty;
        lob::Side     aggressor;
        std::uint64_t ts_ns;
    };

    void remember_trade(const TradeRec& t) {
        if (recent_trades_.size() < kRecentTrades) {
            recent_trades_.push_back(t);
        } else {
            recent_trades_[recent_head_] = t;
            recent_head_ = (recent_head_ + 1) % kRecentTrades;
        }
    }

    // ------------------------------------------------------------- stats

    void record_latency(std::uint64_t ticks) {
        const double ns = tsc_.to_ns(ticks);
        lat_[lat_count_++ % lat_.size()] = static_cast<std::uint32_t>(std::min(ns, 4e9));
        ++ops_in_window_;
    }

    void broadcast_stats() {
        const std::size_t n = std::min<std::size_t>(lat_count_, lat_.size());
        proto::Stats s;
        if (n) {
            std::vector<std::uint32_t> v(lat_.begin(), lat_.begin() + static_cast<std::ptrdiff_t>(n));
            auto pct = [&](double q) {
                const std::size_t k = std::min(n - 1, static_cast<std::size_t>(q * static_cast<double>(n)));
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
                return v[k];
            };
            s.p50_ns = pct(0.50);
            s.p99_ns = pct(0.99);
        }
        s.clients = static_cast<std::uint32_t>(sessions_.size());
        s.accepted = book_.stats().accepted;
        s.trades = book_.stats().trades;
        s.volume = book_.stats().volume;
        s.resting = book_.order_count();
        s.orders_per_sec = ops_in_window_;
        s.msgs_out_per_sec = static_cast<std::uint32_t>(msgs_out_ - msgs_out_last_);
        ops_in_window_ = 0;
        msgs_out_last_ = msgs_out_;
        last_stats_ = s;
        broadcast([&](auto& b) { proto::encode_stats(b, s); });
    }

    Options                                       opt_;
    srv::EventQueue                               events_;
    Book                                          book_;
    srv::MarketSimulator<Server>                  sim_;
    lob::TscClock                                 tsc_;
    net::socket_t                                 listener_ = net::kInvalidSocket;
    std::vector<std::unique_ptr<Conn>>            conns_;
    std::unordered_map<lob::OwnerId, Conn*>       sessions_;
    lob::OwnerId                                  next_session_ = 1;
    std::vector<std::uint8_t>                     scratch_;
    std::vector<TradeRec>                         recent_trades_;
    std::size_t                                   recent_head_ = 0;
    std::array<std::uint32_t, 4096>               lat_{};
    std::uint64_t                                 lat_count_ = 0;
    std::uint32_t                                 ops_in_window_ = 0;
    std::uint64_t                                 msgs_out_ = 0;
    std::uint64_t                                 msgs_out_last_ = 0;
    std::uint64_t                                 bytes_out_ = 0;
    proto::Stats                                  last_stats_{};
};

void usage() {
    std::printf(
        "usage: lob_server [options]\n"
        "  --host <ip>        bind address (default 127.0.0.1)\n"
        "  --port <n>         port (default 8080)\n"
        "  --web <dir>        directory holding the web UI (default: auto-detect ./web)\n"
        "  --no-sim           disable the built-in market simulator\n"
        "  --sim-rate <n>     simulated orders per second (default 40)\n"
        "  --busy-poll        never sleep while waiting for orders: lower latency, uses a full CPU core\n");
}

std::string find_web_root(const char* argv0) {
    std::vector<fs::path> candidates = {"web"};
    std::error_code ec;
    const fs::path exe_dir = fs::absolute(argv0, ec).parent_path();
    if (!ec) {
        candidates.push_back(exe_dir / "web");
        candidates.push_back(exe_dir / ".." / "web");
    }
    for (const auto& c : candidates)
        if (fs::exists(c / "index.html", ec)) return fs::weakly_canonical(c, ec).string();
    return "web";
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--host") opt.host = next();
        else if (a == "--port") opt.port = static_cast<std::uint16_t>(std::stoi(next()));
        else if (a == "--web") opt.web_root = next();
        else if (a == "--no-sim") opt.sim = false;
        else if (a == "--busy-poll") opt.busy_poll = true;
        else if (a == "--sim-rate") opt.sim_rate = std::max(0.0, std::stod(next()));
        else if (a == "--help" || a == "-h") { usage(); return 0; }
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); usage(); return 2; }
    }
    if (opt.web_root.empty()) opt.web_root = find_web_root(argv[0]);
    if (opt.sim_rate <= 0) opt.sim = false;

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    net::System sockets;
    Server server(opt);
    return server.run();
}
