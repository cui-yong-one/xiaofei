#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace xiaofei {

struct Greeting {
    const char* id;
    std::string_view audio;
};

using LocalGreetings = std::array<Greeting, 5>;


template <std::size_t Size>
class GreetingRotation {
public:
    template <typename Random>
    const Greeting* Next(const std::array<Greeting, Size>& clips, Random random) {
        if (cursor_ == count_) {
            count_ = 0;
            cursor_ = 0;
            for (std::size_t i = 0; i < Size; ++i) {
                if (!clips[i].audio.empty()) order_[count_++] = i;
            }
            for (std::size_t i = count_; i > 1; --i) {
                std::swap(order_[i - 1], order_[random() % i]);
            }
            if (count_ > 1 && order_[0] == last_) {
                std::swap(order_[0], order_[1 + random() % (count_ - 1)]);
            }
        }
        return cursor_ < count_ ? &clips[order_[cursor_]] : nullptr;
    }

    void Commit() {
        if (cursor_ < count_) last_ = order_[cursor_++];
    }

private:
    std::array<std::size_t, Size> order_{};
    std::size_t count_ = 0;
    std::size_t cursor_ = 0;
    std::size_t last_ = Size;
};

}  // namespace xiaofei
