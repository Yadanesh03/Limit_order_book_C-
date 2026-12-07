// JSON equivalents of a few wire messages, used only by codec_bench.cpp.
//
// Two implementations, because "JSON" spans a wide range of speeds:
//   fast::  hand-written for these exact messages. Writes into a reused buffer
//           with std::to_chars and reads with a single-pass scanner. No heap use.
//   dom::   generic. Builds a tree of values (std::map of std::string keys) and
//           then converts it, the way a general-purpose JSON library works.
// Both accept keys in any order and reject malformed or incomplete messages.
#pragma once

#include <charconv>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

#include "lob/types.hpp"

namespace json {

inline constexpr std::string_view kSide[] = {"buy", "sell"};
inline constexpr std::string_view kType[] = {"limit", "market"};
inline constexpr std::string_view kTif[]  = {"GTC", "IOC", "FOK"};

template <class E, std::size_t N>
bool parse_enum(std::string_view s, const std::string_view (&names)[N], E& out) {
    for (std::size_t i = 0; i < N; ++i)
        if (s == names[i]) { out = static_cast<E>(i); return true; }
    return false;
}

struct TradeMsg {
    lob::TradeId  id = 0;
    lob::Price    price = 0;
    lob::Qty      qty = 0;
    lob::Side     side = lob::Side::Buy;
    std::uint64_t ts_ns = 0;
};

// ---------------------------------------------------------------------- fast
namespace fast {

template <class I>
void num(std::string& out, std::string_view key, I v) {
    char buf[24];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    out.append(key);
    out.append(buf, r.ptr);
}
inline void str(std::string& out, std::string_view key, std::string_view v) {
    out.append(key);
    out.append(v);
    out.push_back('"');
}

inline void encode_new_order(std::string& out, const lob::NewOrder& o) {
    str(out, R"({"type":"new","side":")", kSide[static_cast<int>(o.side)]);
    str(out, R"(,"ordType":")", kType[static_cast<int>(o.type)]);
    str(out, R"(,"tif":")", kTif[static_cast<int>(o.tif)]);
    num(out, R"(,"qty":)", o.qty);
    num(out, R"(,"price":)", o.price);
    num(out, R"(,"tag":)", o.tag);
    out.push_back('}');
}
inline void encode_trade(std::string& out, const TradeMsg& t) {
    str(out, R"({"type":"trade","side":")", kSide[static_cast<int>(t.side)]);
    num(out, R"(,"id":)", t.id);
    num(out, R"(,"price":)", t.price);
    num(out, R"(,"qty":)", t.qty);
    num(out, R"(,"ts":)", t.ts_ns);
    out.push_back('}');
}
inline void encode_level(std::string& out, lob::Side side, lob::Price price, std::uint64_t qty, std::uint32_t count) {
    str(out, R"({"type":"level","side":")", kSide[static_cast<int>(side)]);
    num(out, R"(,"price":)", price);
    num(out, R"(,"qty":)", qty);
    num(out, R"(,"count":)", count);
    out.push_back('}');
}

inline bool decode_new_order(std::string_view s, lob::NewOrder& o) {
    const char* p = s.data();
    const char* const end = p + s.size();
    auto ws = [&] { while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p; };
    auto eat = [&](char c) { ws(); if (p < end && *p == c) { ++p; return true; } return false; };
    auto string = [&](std::string_view& v) {
        if (!eat('"')) return false;
        const char* b = p;
        while (p < end && *p != '"') { if (*p == '\\') return false; ++p; }  // no escapes in this schema
        if (p == end) return false;
        v = {b, static_cast<std::size_t>(p - b)};
        ++p;
        return true;
    };
    auto integer = [&](auto& v) {
        ws();
        const auto r = std::from_chars(p, end, v);
        if (r.ec != std::errc{}) return false;
        p = r.ptr;
        return true;
    };
    unsigned seen = 0;
    if (!eat('{')) return false;
    do {
        std::string_view key, v;
        if (!string(key) || !eat(':')) return false;
        if (key == "type")         { if (!string(v) || v != "new") return false; seen |= 1; }
        else if (key == "side")    { if (!string(v) || !parse_enum(v, kSide, o.side)) return false; seen |= 2; }
        else if (key == "ordType") { if (!string(v) || !parse_enum(v, kType, o.type)) return false; seen |= 4; }
        else if (key == "tif")     { if (!string(v) || !parse_enum(v, kTif, o.tif)) return false; seen |= 8; }
        else if (key == "qty")     { if (!integer(o.qty)) return false; seen |= 16; }
        else if (key == "price")   { if (!integer(o.price)) return false; seen |= 32; }
        else if (key == "tag")     { if (!integer(o.tag)) return false; seen |= 64; }
        else return false;
    } while (eat(','));
    if (!eat('}')) return false;
    ws();
    return p == end && seen == 127;
}

}  // namespace fast

// ----------------------------------------------------------------------- dom
namespace dom {

struct Value;
using Object = std::map<std::string, Value, std::less<>>;
struct Value {
    std::variant<std::int64_t, std::uint64_t, std::string, std::unique_ptr<Object>> v;
};

inline void dump(std::string& out, const Value& v);
inline void dump(std::string& out, const Object& o) {
    out.push_back('{');
    bool first = true;
    for (const auto& [k, v] : o) {
        if (!first) out.push_back(',');
        first = false;
        out.push_back('"'); out += k; out += "\":";
        dump(out, v);
    }
    out.push_back('}');
}
inline void dump(std::string& out, const Value& v) {
    if (auto* s = std::get_if<std::string>(&v.v)) { out.push_back('"'); out += *s; out.push_back('"'); }
    else if (auto* i = std::get_if<std::int64_t>(&v.v)) fast::num(out, "", *i);
    else if (auto* u = std::get_if<std::uint64_t>(&v.v)) fast::num(out, "", *u);
    else dump(out, *std::get<std::unique_ptr<Object>>(v.v));
}

// Recursive-descent parser for objects, strings and integers.
class Parser {
public:
    explicit Parser(std::string_view s) : p_(s.data()), end_(s.data() + s.size()) {}
    bool parse(Object& o) { return object(o) && (ws(), p_ == end_); }

private:
    void ws() { while (p_ < end_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_; }
    bool eat(char c) { ws(); if (p_ < end_ && *p_ == c) { ++p_; return true; } return false; }
    bool string(std::string& s) {
        if (!eat('"')) return false;
        while (p_ < end_ && *p_ != '"') { if (*p_ == '\\') return false; s.push_back(*p_++); }
        return eat('"');
    }
    bool object(Object& o) {
        if (!eat('{')) return false;
        if (eat('}')) return true;
        do {
            std::string key;
            Value v;
            if (!string(key) || !eat(':') || !value(v)) return false;
            o.insert_or_assign(std::move(key), std::move(v));
        } while (eat(','));
        return eat('}');
    }
    bool value(Value& v) {
        ws();
        if (p_ == end_) return false;
        if (*p_ == '"') { std::string s; if (!string(s)) return false; v.v = std::move(s); return true; }
        if (*p_ == '{') { auto o = std::make_unique<Object>(); if (!object(*o)) return false; v.v = std::move(o); return true; }
        if (*p_ == '-') { std::int64_t i; return number(i, v); }
        std::uint64_t u;
        return number(u, v);
    }
    template <class I>
    bool number(I& i, Value& v) {
        const auto r = std::from_chars(p_, end_, i);
        if (r.ec != std::errc{}) return false;
        p_ = r.ptr;
        v.v = i;
        return true;
    }
    const char* p_;
    const char* end_;
};

inline Value text(std::string_view s) { return Value{std::string(s)}; }

inline std::string encode_new_order(const lob::NewOrder& o) {
    Object j;
    j["type"] = text("new");
    j["side"] = text(kSide[static_cast<int>(o.side)]);
    j["ordType"] = text(kType[static_cast<int>(o.type)]);
    j["tif"] = text(kTif[static_cast<int>(o.tif)]);
    j["qty"].v = std::uint64_t{o.qty};
    j["price"].v = o.price;
    j["tag"].v = o.tag;
    std::string out;
    dump(out, j);
    return out;
}
inline std::string encode_trade(const TradeMsg& t) {
    Object j;
    j["type"] = text("trade");
    j["side"] = text(kSide[static_cast<int>(t.side)]);
    j["id"].v = t.id;
    j["price"].v = t.price;
    j["qty"].v = std::uint64_t{t.qty};
    j["ts"].v = t.ts_ns;
    std::string out;
    dump(out, j);
    return out;
}
inline std::string encode_level(lob::Side side, lob::Price price, std::uint64_t qty, std::uint32_t count) {
    Object j;
    j["type"] = text("level");
    j["side"] = text(kSide[static_cast<int>(side)]);
    j["price"].v = price;
    j["qty"].v = qty;
    j["count"].v = std::uint64_t{count};
    std::string out;
    dump(out, j);
    return out;
}

inline bool decode_new_order(std::string_view s, lob::NewOrder& o) {
    Object j;
    if (!Parser(s).parse(j)) return false;
    auto str = [&](const char* k) -> const std::string* {
        auto it = j.find(k);
        return it == j.end() ? nullptr : std::get_if<std::string>(&it->second.v);
    };
    auto integer = [&](const char* k, auto& out) {
        auto it = j.find(k);
        if (it == j.end()) return false;
        using Out = std::remove_reference_t<decltype(out)>;
        if (auto* u = std::get_if<std::uint64_t>(&it->second.v)) { out = static_cast<Out>(*u); return true; }
        if (auto* i = std::get_if<std::int64_t>(&it->second.v)) { out = static_cast<Out>(*i); return true; }
        return false;
    };
    const std::string *type = str("type"), *side = str("side"), *ord = str("ordType"), *tif = str("tif");
    return type && *type == "new" && side && parse_enum(*side, kSide, o.side) && ord && parse_enum(*ord, kType, o.type) &&
           tif && parse_enum(*tif, kTif, o.tif) && integer("qty", o.qty) && integer("price", o.price) && integer("tag", o.tag);
}

}  // namespace dom
}  // namespace json
