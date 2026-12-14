export module mpmc;
import std;

export namespace concurrent {
template <class element_type, std::size_t capacity_limit = 4096> class queue {
    static_assert(capacity_limit >= 2 && std::has_single_bit(capacity_limit));
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    static_assert(std::is_nothrow_move_assignable_v<element_type>);
    struct alignas(64) cell {
        std::atomic<std::size_t> sequence{0};
        element_type value{};
    };
    std::unique_ptr<cell[]> cells_{std::make_unique<cell[]>(capacity_limit)};
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};

public:
    queue() {
        for (auto&& [position, slot] : std::views::enumerate(std::span{cells_.get(), capacity_limit}))
            slot.sequence.store(static_cast<std::size_t>(position), std::memory_order_relaxed);
    }
    auto push(element_type value) noexcept -> bool {
        auto pos = tail_.load(std::memory_order_relaxed);
        for (;;) {
            auto sequence = cells_[pos & (capacity_limit - 1)].sequence.load(std::memory_order_acquire);
            auto difference = std::bit_cast<std::make_signed_t<std::size_t>>(sequence - pos);
            if (difference == 0) {
                if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                    break;
            } else if (difference < 0)
                return false;
            else
                pos = tail_.load(std::memory_order_relaxed);
        }
        auto& slot = cells_[pos & (capacity_limit - 1)];
        slot.value = std::move(value);
        slot.sequence.store(pos + 1, std::memory_order_release);
        return true;
    }
    auto try_pop(element_type& value) noexcept -> bool {
        auto pos = head_.load(std::memory_order_relaxed);
        for (;;) {
            auto sequence = cells_[pos & (capacity_limit - 1)].sequence.load(std::memory_order_acquire);
            auto difference = std::bit_cast<std::make_signed_t<std::size_t>>(sequence - (pos + 1));
            if (difference == 0) {
                if (head_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                    break;
            } else if (difference < 0)
                return false;
            else
                pos = head_.load(std::memory_order_relaxed);
        }
        auto& slot = cells_[pos & (capacity_limit - 1)];
        value = std::move(slot.value);
        slot.sequence.store(pos + capacity_limit, std::memory_order_release);
        return true;
    }
};
}
