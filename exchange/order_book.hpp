// Exchange-side matching engine: a full-depth (L3, order-by-order) limit order book
// with price-time priority. Every action reports which price levels changed, the trades printed,
// and per-order fills, so the gateway can publish L2 market data and execution reports.
#pragma once
#include <deque>
#include <map>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include "hft/types.hpp"

namespace hft::exch {

enum Owner : uint8_t { BACKGROUND = 0, PARTICIPANT = 1 };

struct Resting {
    OrderId  id;
    Qty      qty;
    uint8_t  owner;
    uint64_t cl_ord_id;
};

struct Level {
    std::deque<Resting> q;     // FIFO = time priority
    int64_t total = 0;
};

struct LevelTouch { Side side; Price price; };
struct TradeNote  { Side aggressor; Price price; Qty qty; };
struct FillNote   { uint8_t owner; uint64_t cl_ord_id; Side side; Price price; Qty qty; Qty leaves; };

struct Events {
    std::vector<LevelTouch> touched;
    std::vector<TradeNote>  trades;
    std::vector<FillNote>   fills;
    void clear() { touched.clear(); trades.clear(); fills.clear(); }
};

class OrderBook {
public:
    struct Result { OrderId id; Qty filled; Qty rested; };

    Result submit(Side side, Price limit, Qty qty, uint8_t owner, uint64_t cl, bool ioc, Events& ev) {
        Qty remaining = qty;
        if (side == Side::Buy)
            remaining = match(asks_, side, remaining, owner, cl, ev, [limit](Price p) { return p <= limit; });
        else
            remaining = match(bids_, side, remaining, owner, cl, ev, [limit](Price p) { return p >= limit; });

        Result r{0, qty - remaining, 0};
        if (remaining > 0 && !ioc) {
            r.id = next_id_++;
            r.rested = remaining;
            Level& lvl = (side == Side::Buy) ? bids_[limit] : asks_[limit];
            lvl.q.push_back({r.id, remaining, owner, cl});
            lvl.total += remaining;
            index_[r.id] = {side, limit};
            ev.touched.push_back({side, limit});
        }
        return r;
    }

    // Removes a resting order. Returns false if it no longer exists (already filled).
    bool cancel(OrderId id, Events& ev, Resting* out = nullptr) {
        auto it = index_.find(id);
        if (it == index_.end()) return false;
        auto [side, px] = it->second;
        index_.erase(it);
        if (side == Side::Buy) return remove_from(bids_, side, px, id, ev, out);
        return remove_from(asks_, side, px, id, ev, out);
    }

    bool  contains(OrderId id) const { return index_.count(id) != 0; }
    Price best_bid() const { return bids_.empty() ? kNoPrice : bids_.begin()->first; }
    Price best_ask() const { return asks_.empty() ? kNoPrice : asks_.begin()->first; }

    Qty qty_at(Side s, Price px) const {
        if (s == Side::Buy) { auto it = bids_.find(px); return it == bids_.end() ? 0 : static_cast<Qty>(it->second.total); }
        auto it = asks_.find(px);
        return it == asks_.end() ? 0 : static_cast<Qty>(it->second.total);
    }

    template <typename F>
    void for_levels(Side s, int depth, F&& f) const {
        int n = 0;
        if (s == Side::Buy) { for (auto& [px, l] : bids_) { if (n++ >= depth) break; f(px, static_cast<Qty>(l.total)); } }
        else                { for (auto& [px, l] : asks_) { if (n++ >= depth) break; f(px, static_cast<Qty>(l.total)); } }
    }

    size_t order_count() const { return index_.size(); }

private:
    template <typename Book, typename Crosses>
    Qty match(Book& book, Side aggr, Qty remaining, uint8_t owner, uint64_t cl, Events& ev, Crosses crosses) {
        while (remaining > 0 && !book.empty() && crosses(book.begin()->first)) {
            auto lvl_it = book.begin();
            const Price px = lvl_it->first;
            Level& lvl = lvl_it->second;
            Qty level_traded = 0;
            while (remaining > 0 && !lvl.q.empty()) {
                Resting& r = lvl.q.front();
                const Qty take = std::min(remaining, r.qty);
                r.qty -= take;
                remaining -= take;
                lvl.total -= take;
                level_traded += take;
                ev.fills.push_back({r.owner, r.cl_ord_id, opposite(aggr), px, take, r.qty});   // passive side
                ev.fills.push_back({owner, cl, aggr, px, take, remaining});                    // aggressor side
                if (r.qty == 0) { index_.erase(r.id); lvl.q.pop_front(); }
            }
            ev.trades.push_back({aggr, px, level_traded});
            ev.touched.push_back({opposite(aggr), px});
            if (lvl.q.empty()) book.erase(lvl_it);
        }
        return remaining;
    }

    template <typename Book>
    bool remove_from(Book& book, Side side, Price px, OrderId id, Events& ev, Resting* out) {
        auto lit = book.find(px);
        if (lit == book.end()) return false;
        auto& q = lit->second.q;
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (it->id == id) {
                if (out) *out = *it;
                lit->second.total -= it->qty;
                q.erase(it);
                if (q.empty()) book.erase(lit);
                ev.touched.push_back({side, px});
                return true;
            }
        }
        return false;
    }

    std::map<Price, Level, std::greater<Price>> bids_;   // best (highest) first
    std::map<Price, Level, std::less<Price>>    asks_;   // best (lowest) first
    std::unordered_map<OrderId, std::pair<Side, Price>> index_;
    OrderId next_id_ = 1;
};

} // namespace hft::exch
