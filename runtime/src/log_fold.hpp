#pragma once

#include <cstdint>
#include <string>

namespace ps2 {

inline bool round_count(std::uint64_t n) {
    if (n < 10) return false;
    while (n % 10 == 0) n /= 10;
    return n == 1;
}

inline bool list_bad_address(std::uint64_t nth) { return nth <= 20; }

class LineFold {
public:
    template <class Out> void line(const std::string &text, Out out) {
        if (times_ != 0 && text == last_) {
            ++times_;
            if (times_ == 2) out(text);
            else if (round_count(times_)) say(out);
            return;
        }
        end(out);
        last_ = text;
        times_ = 1;
        out(text);
    }
    template <class Out> void end(Out out) {
        if (times_ > 2 && said_ != times_) say(out);
        times_ = said_ = 0;
    }

private:
    template <class Out> void say(Out out) {
        said_ = times_;
        out("(" + std::to_string(times_) + " times: " + last_ + ")");
    }
    std::string last_;
    std::uint64_t times_ = 0, said_ = 0;
};

inline LineFold &iop_tty_fold() {
    static LineFold fold;
    return fold;
}

}
