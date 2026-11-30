#pragma once
#include <string_view>

inline int XiaofeiVoiceTimerMinutes(std::string_view text) {
    for (auto prefix : {std::string_view("请"), std::string_view("帮我"),
                        std::string_view("设置"), std::string_view("开始")}) {
        if (text.starts_with(prefix)) text.remove_prefix(prefix.size());
    }
    constexpr std::string_view keyword = "倒计时";
    if (!text.starts_with(keyword)) return 0;
    text.remove_prefix(keyword.size());
    while (text.starts_with(" ")) text.remove_prefix(1);
    auto unit = text.find("分钟");
    if (unit == text.npos) return 0;
    const auto suffix = text.substr(unit + std::string_view("分钟").size());
    if (!suffix.empty() && suffix != "。" && suffix != "！" && suffix != "." && suffix != "!") return 0;
    const auto number = text.substr(0, unit);
    if (number.empty()) return 0;
    if (number.front() >= '0' && number.front() <= '9') {
        int minutes = 0;
        for (char c : number) {
            if (c < '0' || c > '9') return 0;
            minutes = minutes * 10 + c - '0';
            if (minutes > 120) return 0;
        }
        return minutes;
    }
    auto digit = [](std::string_view word) {
        constexpr std::string_view digits[] = {"零", "一", "二", "三", "四", "五", "六", "七", "八", "九"};
        for (int i = 0; i < 10; ++i) if (word == digits[i]) return i;
        return word == "两" ? 2 : -1;
    };
    auto parse_under_hundred = [&](std::string_view word) {
        const auto tens = word.find("十");
        if (tens == word.npos) return digit(word);
        const auto front = word.substr(0, tens);
        const auto back = word.substr(tens + std::string_view("十").size());
        const int a = front.empty() ? 1 : digit(front);
        const int b = back.empty() ? 0 : digit(back);
        return a > 0 && b >= 0 ? a * 10 + b : -1;
    };
    int minutes;
    if (number.starts_with("一百")) {
        auto rest = number.substr(std::string_view("一百").size());
        if (rest.starts_with("零")) rest.remove_prefix(std::string_view("零").size());
        const int tail = rest.empty() ? 0 : parse_under_hundred(rest);
        minutes = tail >= 0 ? 100 + tail : 0;
    } else {
        minutes = parse_under_hundred(number);
    }
    return minutes >= 1 && minutes <= 120 ? minutes : 0;
}
