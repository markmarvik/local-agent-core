#pragma once

#include <optional>
#include <string>

namespace la {

struct CronExpr {
    unsigned long long min_bits = 0;
    unsigned int hour_bits = 0;
    unsigned int dom_bits = 0;
    unsigned int mon_bits = 0;
    unsigned int dow_bits = 0;
    bool dom_any = false;
    bool dow_any = false;
    bool ok = false;
};

bool parse_cron(const std::string& text, CronExpr& out, std::string& err);
std::optional<long long> cron_next_ms(const CronExpr& expr, long long after_ms);
std::optional<long long> cron_next_ms(const std::string& text, long long after_ms);

void set_now_ms_for_test(long long ms);
void clear_now_ms_for_test();
long long current_now_ms();

}  // namespace la
