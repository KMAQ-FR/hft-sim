// Feed handler: decodes multicast packets, detects sequence gaps, maintains an L2 book per venue,
// and emits a compact top-of-book Event to the strategy thread whenever the touch changes or trades print.
//
// The local book is a flat array indexed by price (one slot per tick), the usual HFT layout:
// O(1) level updates, best-price tracking with short scans, no allocation after start-up.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>
#include "hft/protocol.hpp"
#include "hft/latency.hpp"
#include "events.hpp"

namespace hft::engine {

class LocalBook {
public:
    static constexpr int kLevels = 16384;

    void clear() {
        bids_.assign(kLevels, 0);
        asks_.assign(kLevels, 0);
        best_bid_ = kNoPrice;
        best_ask_ = kNoPrice;
    }

    // Returns false if the price falls outside the array window.
    bool set(Side s, Price px, Qty qty) {
        if (base_ == kNoPrice) { base_ = px - kLevels / 2; clear(); }
        const int64_t i = px - base_;
        if (i < 0 || i >= kLevels) return false;
        if (s == Side::Buy) {
            bids_[i] = qty;
            if (qty > 0 && (best_bid_ == kNoPrice || px > best_bid_)) best_bid_ = px;
            else if (qty == 0 && px == best_bid_) best_bid_ = scan_down(i);
        } else {
            asks_[i] = qty;
            if (qty > 0 && (best_ask_ == kNoPrice || px < best_ask_)) best_ask_ = px;
            else if (qty == 0 && px == best_ask_) best_ask_ = scan_up(i);
        }
        return true;
    }

    Price best_bid() const { return best_bid_; }
    Price best_ask() const { return best_ask_; }
    Qty bid_qty() const { return best_bid_ == kNoPrice ? 0 : bids_[best_bid_ - base_]; }
    Qty ask_qty() const { return best_ask_ == kNoPrice ? 0 : asks_[best_ask_ - base_]; }

private:
    Price scan_down(int64_t i) const { for (int64_t j = i - 1; j >= 0; --j) if (bids_[j] > 0) return base_ + j; return kNoPrice; }
    Price scan_up(int64_t i) const { for (int64_t j = i + 1; j < kLevels; ++j) if (asks_[j] > 0) return base_ + j; return kNoPrice; }

    std::vector<Qty> bids_, asks_;
    Price base_ = kNoPrice, best_bid_ = kNoPrice, best_ask_ = kNoPrice;
};

class FeedHandler {
public:
    explicit FeedHandler(uint8_t venue) : venue_(venue) {}

    // Returns true and fills `out` if the strategy should hear about this packet.
    bool on_packet(const uint8_t* buf, size_t len, uint64_t rx_ns, Event& out) {
        if (len < sizeof(wire::MdHeader)) return false;
        wire::MdHeader h;
        std::memcpy(&h, buf, sizeof(h));
        if (len < sizeof(h) + h.count * sizeof(wire::MdMsg)) return false;
        ++packets_;
        wire_latency_.record(rx_ns > h.send_ns ? rx_ns - h.send_ns : 0);

        const auto* msgs = reinterpret_cast<const wire::MdMsg*>(buf + sizeof(h));
        const bool is_snapshot = h.count > 0 && msgs[0].type == 'C';

        if (expected_seq_ != 0 && h.seq != expected_seq_) {
            if (h.seq > expected_seq_) { gaps_ += h.seq - expected_seq_; stale_ = true; }   // lost packets
            else return false;                                                          // duplicate / old
        }
        expected_seq_ = h.seq + 1;
        if (stale_ && !is_snapshot) return emit_stale(rx_ns, h.seq, out);

        const Price pb = book_.best_bid(), pa = book_.best_ask();
        const Qty qb = book_.bid_qty(), qa = book_.ask_qty();
        int64_t flow = 0;
        for (uint8_t i = 0; i < h.count; ++i) {
            wire::MdMsg m;
            std::memcpy(&m, &msgs[i], sizeof(m));
            switch (m.type) {
                case 'C': book_.clear(); stale_ = false; stale_reported_ = false; ++snapshots_; break;
                case 'L': book_.set(m.side == 0 ? Side::Buy : Side::Sell, m.price, m.qty); break;
                case 'T': flow += (m.side == 0 ? +1 : -1) * static_cast<int64_t>(m.qty); break;
                default: break;
            }
        }
        const bool changed = book_.best_bid() != pb || book_.best_ask() != pa ||
                             book_.bid_qty() != qb || book_.ask_qty() != qa || flow != 0;
        if (!changed) return false;
        out = Event{};
        out.kind = EV_BOOK; out.venue = venue_; out.stale = 0;
        out.bid_px = book_.best_bid(); out.ask_px = book_.best_ask();
        out.bid_qty = book_.bid_qty(); out.ask_qty = book_.ask_qty();
        out.trade_flow = flow; out.id = h.seq; out.rx_ns = rx_ns;
        return true;
    }

    uint64_t packets() const { return packets_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t snapshots() const { return snapshots_; }
    const LatencyHistogram& wire_latency() const { return wire_latency_; }

private:
    bool emit_stale(uint64_t rx_ns, uint32_t seq, Event& out) {
        if (stale_reported_) return false;          // tell the strategy once per gap
        out = Event{};
        out.kind = EV_BOOK; out.venue = venue_; out.stale = 1; out.id = seq; out.rx_ns = rx_ns;
        out.bid_px = kNoPrice; out.ask_px = kNoPrice;
        stale_reported_ = true;
        return true;
    }

    uint8_t venue_;
    LocalBook book_;
    uint32_t expected_seq_ = 0;
    bool stale_reported_ = false;
    bool stale_ = true;            // stale until the first snapshot arrives
    uint64_t packets_ = 0, gaps_ = 0, snapshots_ = 0;
    LatencyHistogram wire_latency_;
};

} // namespace hft::engine
