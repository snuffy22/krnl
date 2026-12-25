#pragma once

#include "hwmon/core/hwmon.h"
#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace telemetry {
using std::string_view;

inline std::optional<unsigned> number(string_view line, string_view key) {
    auto pos = line.find(key);
    if (pos == line.npos)
        return {};
    auto start = line.data() + pos + key.size(), end = line.data() + line.size();
    unsigned value;
    auto [ptr, error] = std::from_chars(start, end, value);
    if (error != std::errc{} || (ptr != end && *ptr != ' ' && *ptr != '\n'))
        return {};
    return value;
}

inline std::string model(string_view info) {
    auto start = info.find("model name");
    if (start == info.npos || (start = info.find(':', start)) == info.npos)
        return "krnl";
    info.remove_prefix(start + 1);
    std::string name(info.substr(0, info.find('\n')));
    for (auto token : {"(R)", "(TM)", " CPU"}) {
        auto pos = name.find(token);
        if (pos != name.npos)
            name.erase(pos, string_view(token).size());
    }
    name.erase(0, name.find_first_not_of(' '));
    if (auto pos = name.find(" @ "); pos != name.npos)
        name.resize(pos);
    return name.empty() ? "krnl" : name;
}

inline string_view next_line(string_view &data) {
    auto end = data.find('\n');
    auto line = data.substr(0, end);
    data.remove_prefix(end == data.npos ? data.size() : end + 1);
    return line;
}

// Firmware-managed P-states expose instantaneous MHz through cpupower.
inline unsigned driver_mhz(string_view text) {
    uint64_t sum = 0;
    unsigned count = 0;
    while (!text.empty()) {
        auto line = next_line(text);
        auto speed = number(line, " speed=");
        if (line.starts_with("cpu") && speed && *speed && *speed < 10000) {
            sum += *speed;
            ++count;
        }
    }
    return count ? (sum + count / 2) / count : 0;
}

struct Counters {
    uint64_t actual = 0, base = 0, tsc = 0;
};

// Like cpupower, measure the clock while awake. Weight each CPU by its
// non-idle cycles so a sleeping core doesn't pull down the displayed rate.
inline unsigned clock_mhz(const std::vector<Counters> &last, const std::vector<Counters> &now, uint64_t us) {
    if (!us || last.size() != now.size())
        return 0;
    double weighted = 0, cycles = 0;
    for (size_t i = 0; i < now.size(); ++i) {
        const auto &a = last[i], &b = now[i];
        if (!a.tsc || b.tsc <= a.tsc || b.base <= a.base || b.actual < a.actual)
            continue;
        weighted += double(b.actual - a.actual) * (b.tsc - a.tsc) / us;
        cycles += b.base - a.base;
    }
    double mhz = cycles ? weighted / cycles : 0;
    return mhz >= 1 && mhz < 9999.5 ? unsigned(mhz + 0.5) : 0;
}

struct Energy {
    struct Package { unsigned units, shift; };
    std::unordered_map<unsigned, Package> previous;

    std::optional<float> sample(string_view text, uint64_t us) {
        decltype(previous) current;
        double watts = 0;
        bool valid = us != 0;
        while (!text.empty()) {
            auto line = next_line(text);
            if (!line.starts_with("package="))
                continue;
            auto id = number(line, "package="), units = number(line, " e_package="), shift = number(line, " shift=");
            if (!id || !units || !shift || *shift > 31) {
                valid = false;
                continue;
            }
            current[*id] = {*units, *shift};
            auto old = previous.find(*id);
            if (!us || old == previous.end() || old->second.shift != *shift) {
                valid = false;
                continue;
            }
            // RAPL energy wraps at 32 bits.
            uint32_t delta = *units - old->second.units;
            watts += double(delta) * 1e6 / (1ULL << *shift) / us;
        }
        valid &= !current.empty() && current.size() == previous.size();
        previous.swap(current);
        if (!valid)
            return {};
        return float(watts);
    }
};

struct Temperatures {
    int package = -1, die = -1, control = -1, hottest = -1;
    std::unordered_map<uint64_t, int> cores;

    explicit Temperatures(string_view text) {
        while (!text.empty()) {
            auto line = next_line(text);
            hwmon::Reading r;
            if (!hwmon::parse_line(line.data(), line.size(), &r) || r.fault || r.error ||
                r.type != hwmon::Type::kTemp || r.value < 0 || r.value > 200000)
                continue;
            int c = (r.value + 500) / 1000;
            string_view label(r.label);
            if (label.starts_with("Package id "))
                package = std::max(package, c);
            else if (label.starts_with("Core ")) {
                if (auto core = number(label, "Core ")) {
                    cores[(uint64_t(r.addr) << 32) | *core] = c;
                    hottest = std::max(hottest, c);
                }
            } else if (label == "Tdie")
                die = std::max(die, c);
            else if (label == "Tctl" || (label.empty() && string_view(r.ch) == "temp1"))
                control = std::max(control, c);
        }
    }
    int total() const {
        return package >= 0 ? package : die >= 0 ? die : control >= 0 ? control : hottest;
    }
};
} // namespace telemetry
