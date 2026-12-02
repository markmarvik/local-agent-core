#include "cron.hpp"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cctype>
#include <cstring>
#include <ctime>
#include <sstream>
#include <vector>

namespace la {

namespace {

std::atomic<long long> g_now_override{-1};

std::string trim_copy(std::string s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

int month_name(const std::string& s) {
    static const char* names[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                  "jul", "aug", "sep", "oct", "nov", "dec"};
    for (int i = 0; i < 12; ++i)
        if (s == names[i]) return i + 1;
    return -1;
}

int dow_name(const std::string& s) {
    static const char* names[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
    for (int i = 0; i < 7; ++i)
        if (s == names[i]) return i;
    return -1;
}

bool parse_number(const std::string& raw, int lo, int hi, bool months, bool dow, int& out) {
    if (raw.empty()) return false;
    std::string s = lower_copy(raw);
    if (months) {
        int m = month_name(s);
        if (m >= 0) {
            out = m;
            return true;
        }
    }
    if (dow) {
        int d = dow_name(s);
        if (d >= 0) {
            out = d;
            return true;
        }
    }
    if (s[0] == '+' || s[0] == '-') return false;
    std::size_t idx = 0;
    int v = 0;
    try {
        v = std::stoi(s, &idx);
    } catch (...) {
        return false;
    }
    if (idx != s.size()) return false;
    if (v < lo || v > hi) return false;
    out = v;
    return true;
}

bool set_bits(unsigned long long& bits, int lo, int hi, int step, int vmin, int vmax, bool dow) {
    if (step <= 0) return false;
    if (lo < vmin || hi > vmax || lo > hi) return false;
    for (int i = lo; i <= hi; i += step) {
        int b = (dow && i == 7) ? 0 : i;
        bits |= (1ULL << b);
    }
    return bits != 0;
}

bool parse_field(const std::string& field, int vmin, int vmax, bool months, bool dow, unsigned long long& bits,
                 std::string& err) {
    bits = 0;
    if (field.empty()) {
        err = "empty cron field";
        return false;
    }
    std::stringstream ss(field);
    std::string part;
    bool any = false;
    while (std::getline(ss, part, ',')) {
        if (part.empty()) {
            err = "empty cron list item";
            return false;
        }
        int step = 1;
        std::string range = part;
        auto slash = part.find('/');
        if (slash != std::string::npos) {
            range = part.substr(0, slash);
            if (!parse_number(part.substr(slash + 1), 1, vmax, false, false, step)) {
                err = "invalid cron step";
                return false;
            }
        }
        int lo = vmin, hi = vmax;
        if (range == "*") {
            lo = vmin;
            hi = vmax;
        } else {
            auto dash = range.find('-');
            if (dash != std::string::npos) {
                if (!parse_number(range.substr(0, dash), vmin, vmax, months, dow, lo) ||
                    !parse_number(range.substr(dash + 1), vmin, vmax, months, dow, hi)) {
                    err = "invalid cron range";
                    return false;
                }
            } else {
                if (!parse_number(range, vmin, vmax, months, dow, lo)) {
                    err = "invalid cron value";
                    return false;
                }
                hi = (slash != std::string::npos) ? vmax : lo;
            }
        }
        unsigned long long add = 0;
        if (!set_bits(add, lo, hi, step, vmin, vmax, dow)) {
            err = "invalid cron range";
            return false;
        }
        bits |= add;
        any = true;
    }
    if (!any) {
        err = "empty cron field";
        return false;
    }
    return true;
}

bool bit(unsigned long long bits, int v) { return (bits & (1ULL << v)) != 0; }

bool is_repeat_hour(time_t t, const std::tm& got) {
    if (got.tm_isdst != 0) return false;
    time_t earlier = t - 3600;
    std::tm prev{};
    if (!localtime_r(&earlier, &prev)) return false;
    return prev.tm_year == got.tm_year && prev.tm_mon == got.tm_mon && prev.tm_mday == got.tm_mday &&
           prev.tm_hour == got.tm_hour && prev.tm_min == got.tm_min && prev.tm_isdst > 0;
}

bool matches(const CronExpr& e, const std::tm& t) {
    int mon = t.tm_mon + 1;
    int dow = t.tm_wday;
    if (!bit(e.min_bits, t.tm_min) || !bit(e.hour_bits, t.tm_hour) || !bit(e.mon_bits, mon)) return false;
    bool dom_ok = e.dom_any || bit(e.dom_bits, t.tm_mday);
    bool dow_ok = e.dow_any || bit(e.dow_bits, dow);
    if (e.dom_any && e.dow_any) return true;
    if (!e.dom_any && !e.dow_any) return dom_ok || dow_ok;
    return dom_ok && dow_ok;
}

}  // namespace

void set_now_ms_for_test(long long ms) { g_now_override.store(ms); }

void clear_now_ms_for_test() { g_now_override.store(-1); }

long long current_now_ms() {
    long long o = g_now_override.load();
    if (o >= 0) return o;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool parse_cron(const std::string& text, CronExpr& out, std::string& err) {
    out = CronExpr{};
    std::string s = trim_copy(text);
    std::vector<std::string> fields;
    std::stringstream ss(s);
    std::string f;
    while (ss >> f) fields.push_back(f);
    if (fields.size() != 5) {
        err = "cron must have 5 fields";
        return false;
    }
    unsigned long long min_bits = 0, hour = 0, dom = 0, mon = 0, dow = 0;
    if (!parse_field(fields[0], 0, 59, false, false, min_bits, err)) return false;
    if (!parse_field(fields[1], 0, 23, false, false, hour, err)) return false;
    if (!parse_field(fields[2], 1, 31, false, false, dom, err)) return false;
    if (!parse_field(fields[3], 1, 12, true, false, mon, err)) return false;
    if (!parse_field(fields[4], 0, 7, false, true, dow, err)) return false;
    out.min_bits = min_bits;
    out.hour_bits = static_cast<unsigned int>(hour);
    out.dom_bits = static_cast<unsigned int>(dom);
    out.mon_bits = static_cast<unsigned int>(mon);
    out.dow_bits = static_cast<unsigned int>(dow);
    out.dom_any = fields[2] == "*";
    out.dow_any = fields[4] == "*";
    out.ok = true;
    return true;
}

std::optional<long long> cron_next_ms(const CronExpr& expr, long long after_ms) {
    if (!expr.ok) return std::nullopt;
    if (after_ms < 0) after_ms = 0;
    time_t start = static_cast<time_t>(after_ms / 1000);
    start = (start / 60 + 1) * 60;
    const int kMax = 366 * 24 * 60 * 5;
    for (int i = 0; i < kMax; ++i) {
        time_t t = start + static_cast<time_t>(i) * 60;
        std::tm got{};
        if (!localtime_r(&t, &got)) continue;
        if (is_repeat_hour(t, got)) continue;
        if (matches(expr, got)) return static_cast<long long>(t) * 1000;
    }
    return std::nullopt;
}

std::optional<long long> cron_next_ms(const std::string& text, long long after_ms) {
    CronExpr e;
    std::string err;
    if (!parse_cron(text, e, err)) return std::nullopt;
    return cron_next_ms(e, after_ms);
}

}  // namespace la
