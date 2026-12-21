// Shared LOBSTER helpers for the replay tools: parse the message / checkpoint files, keep the visible book,
// and turn each LOBSTER message into the engine's own wire packet (wire::MdMsg), exactly as the exchange sends them.
//
// LOBSTER message file: time (s after midnight), type, order id, size, price ($ * 10000), direction (+1 buy / -1 sell)
//   type 1 submit, 2 partial cancel, 3 delete, 4 visible execution, 5 hidden execution, 7 trading halt.
// A level-N file only reports events inside the top N price levels, so the book kept here drops levels pushed beyond
// N (they would go stale) and removes any stale level that a new resting order proves wrong.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include "hft/protocol.hpp"

namespace hft::replay {

constexpr int64_t kPxDiv = 100;   // LOBSTER price units ($/10000) -> engine ticks ($0.01)

struct Msg { uint64_t t_ns; int type; int64_t id, size, price; int dir; };

// "34200.01399412" -> ns since midnight, exact (no floating point).
inline uint64_t parse_time_ns(const std::string& s) {
    const auto dot = s.find('.');
    const uint64_t sec = std::stoull(s.substr(0, dot));
    uint64_t frac = 0;
    if (dot != std::string::npos) {
        std::string f = s.substr(dot + 1);
        f.resize(9, '0');
        frac = std::stoull(f.substr(0, 9));
    }
    return sec * 1'000'000'000ULL + frac;
}

inline std::vector<Msg> load_messages(const std::string& path) {
    std::ifstream in(path);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); std::exit(1); }
    std::vector<Msg> v;
    v.reserve(1 << 20);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string tok[6];
        for (auto& t : tok) std::getline(ss, t, ',');
        v.push_back({parse_time_ns(tok[0]), std::stoi(tok[1]), std::stoll(tok[2]), std::stoll(tok[3]),
                     std::stoll(tok[4]), std::stoi(tok[5])});
    }
    return v;
}

struct Check { size_t row; int64_t ask, asksz, bid, bidsz; };

// "row0,<full orderbook row 0>" seeds the book; "row,ask,asksz,bid,bidsz" lines check the reconstruction.
inline void load_checkpoints(const std::string& path, std::vector<int64_t>& row0, std::vector<Check>& checks) {
    std::ifstream in(path);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); std::exit(1); }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string first, tok;
        std::getline(ss, first, ',');
        std::vector<int64_t> f;
        while (std::getline(ss, tok, ',')) f.push_back(std::stoll(tok));
        if (first == "row0") row0 = f;
        else checks.push_back({std::stoull(first), f[0], f[1], f[2], f[3]});
    }
}

class PacketWriter {   // builds wire-format packets exactly as the exchange would send them
public:
    void begin(uint32_t seq, uint64_t ns) {
        wire::MdHeader h{};
        h.seq = seq; h.venue = 0; h.count = 0; h.send_ns = ns;
        std::memcpy(buf_, &h, sizeof(h));
        count_ = 0;
    }
    void add(char type, int side, int32_t qty, int64_t price) {
        if (count_ >= wire::kMaxMdMsgs) return;
        wire::MdMsg m{};
        m.type = static_cast<uint8_t>(type); m.side = static_cast<uint8_t>(side); m.qty = qty; m.price = price;
        std::memcpy(buf_ + sizeof(wire::MdHeader) + count_ * sizeof(wire::MdMsg), &m, sizeof(m));
        ++count_;
        buf_[5] = static_cast<uint8_t>(count_);          // MdHeader::count
    }
    const uint8_t* data() const { return buf_; }
    size_t size() const { return sizeof(wire::MdHeader) + count_ * sizeof(wire::MdMsg); }
private:
    alignas(64) uint8_t buf_[wire::kMaxMdPacket];
    size_t count_ = 0;
};

// Visible-book reconstruction (LOBSTER units) + conversion of each message into one packet.
class BookBuilder {
public:
    std::map<int64_t, int64_t> bids, asks;
    uint64_t subpenny = 0, out_of_view = 0, healed = 0, halts = 0, trades_vis = 0, trades_hidden = 0;

    BookBuilder(const std::vector<int64_t>& row0) : levels_(static_cast<int>(row0.size() / 4)) {
        for (int l = 0; l < levels_; ++l) {
            asks[row0[4 * l + 0]] = row0[4 * l + 1];
            bids[row0[4 * l + 2]] = row0[4 * l + 3];
        }
    }
    int levels() const { return levels_; }

    void snapshot(PacketWriter& pw, uint32_t seq, uint64_t ns) const {
        pw.begin(seq, ns);
        pw.add('C', 0, 0, 0);
        for (auto& [px, q] : bids) pw.add('L', 0, static_cast<int32_t>(q), px / kPxDiv);
        for (auto& [px, q] : asks) pw.add('L', 1, static_cast<int32_t>(q), px / kPxDiv);
    }

    int64_t level_qty(int side, int64_t px) const {
        const auto& b = side == 0 ? bids : asks;
        auto it = b.find(px);
        return it == b.end() ? 0 : it->second;
    }

    // Returns false for messages that carry nothing for the feed (halts).
    bool apply(const Msg& m, PacketWriter& pw, uint32_t seq) {
        if (m.type == 7) { ++halts; return false; }
        if (m.price % kPxDiv) ++subpenny;
        const int side = m.dir == 1 ? 0 : 1;                  // side of the resting order
        auto& book = side == 0 ? bids : asks;
        pw.begin(seq, m.t_ns);
        if (m.type >= 1 && m.type <= 4) {
            int64_t& q = book[m.price];
            q += (m.type == 1) ? m.size : -m.size;
            if (q < 0) { ++out_of_view; q = 0; }              // order rested there while the level was out of view
            pw.add('L', side, static_cast<int32_t>(q), m.price / kPxDiv);
            if (q == 0) book.erase(m.price);
            if (m.type == 1) {                                // a resting order can never cross the opposite side
                auto& opp = side == 0 ? asks : bids;
                int n = 0;
                while (!opp.empty() && n < 8) {
                    auto it = side == 0 ? opp.begin() : std::prev(opp.end());
                    const bool crossed = side == 0 ? it->first <= m.price : it->first >= m.price;
                    if (!crossed) break;
                    pw.add('L', 1 - side, 0, it->first / kPxDiv);
                    opp.erase(it);
                    ++n; ++healed;
                }
            }
            while (static_cast<int>(book.size()) > levels_) {   // levels beyond N stop being updated: drop them
                auto it = side == 0 ? book.begin() : std::prev(book.end());
                pw.add('L', side, 0, it->first / kPxDiv);
                book.erase(it);
            }
        }
        if (m.type == 4 || m.type == 5) {                    // trade: aggressor is the opposite side
            pw.add('T', 1 - side, static_cast<int32_t>(m.size), m.price / kPxDiv);
            (m.type == 4 ? trades_vis : trades_hidden)++;
        }
        return true;
    }

private:
    int levels_;
};

} // namespace hft::replay
