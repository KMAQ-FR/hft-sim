// Tiny `--key value` command-line parser plus the shared venue layout.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>

namespace hft {

class Args {
public:
    Args(int argc, char** argv) {
        for (int i = 1; i < argc; ++i) {
            std::string k = argv[i];
            if (k.rfind("--", 0) != 0) continue;
            k = k.substr(2);
            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) kv_[k] = argv[++i];
            else kv_[k] = "1";
        }
    }
    std::string str(const std::string& k, const std::string& d) const { auto it = kv_.find(k); return it == kv_.end() ? d : it->second; }
    long        num(const std::string& k, long d) const { auto it = kv_.find(k); return it == kv_.end() ? d : std::strtol(it->second.c_str(), nullptr, 10); }
    double      dbl(const std::string& k, double d) const { auto it = kv_.find(k); return it == kv_.end() ? d : std::strtod(it->second.c_str(), nullptr); }
    bool        flag(const std::string& k) const { return kv_.count(k) != 0; }
private:
    std::map<std::string, std::string> kv_;
};

// Two venues listing the same instrument. Venue 0 = co-located (short wire), venue 1 = remote.
struct VenueSpec {
    const char* name;
    const char* mcast_group;
    uint16_t    mcast_port;
    uint16_t    order_port;
    double      taker_fee_ticks;   // fee per share when removing liquidity, in ticks
    double      maker_fee_ticks;   // fee per share when providing liquidity (negative = rebate)
};

inline constexpr VenueSpec kVenues[2] = {
    {"VENUE_A", "239.10.10.1", 30001, 31001, 0.10, 0.02},
    {"VENUE_B", "239.10.10.2", 30002, 31002, 0.05, 0.00},
};
inline constexpr int kNumVenues = 2;

} // namespace hft
