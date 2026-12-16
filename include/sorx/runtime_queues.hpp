#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace sorx::runtime {

enum class EgressClass : std::uint8_t {
    cancel_or_risk_off,
    new_or_replacement,
};

namespace detail {

// The containing queue holds its lock and checks available space before a push.
template <typename T>
class QueueRing final {
public:
    explicit QueueRing(std::size_t capacity) : slots_(capacity) {}

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] T& front() noexcept { return *slots_[head_]; }
    [[nodiscard]] const T& front() const noexcept { return *slots_[head_]; }

    void push_back(T&& value) {
        emplace_back(std::move(value));
    }

    template <typename... Args>
    void emplace_back(Args&&... args) {
        slots_[tail_].emplace(std::forward<Args>(args)...);
        tail_ = next(tail_);
        ++size_;
    }

    void pop_front() noexcept {
        slots_[head_].reset();
        head_ = next(head_);
        --size_;
    }

private:
    [[nodiscard]] std::size_t next(std::size_t index) const noexcept {
        return index + 1 == slots_.size() ? 0 : index + 1;
    }

    std::vector<std::optional<T>> slots_;
    std::size_t head_{};
    std::size_t tail_{};
    std::size_t size_{};
};

}  // namespace detail

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(const std::size_t capacity)
        : capacity_(capacity), values_(capacity) {
        if (capacity_ == 0U) {
            throw std::invalid_argument("bounded queue capacity must be positive");
        }
    }

    [[nodiscard]] bool try_push(T value) {
        return try_emplace(std::move(value));
    }

    template <typename... Args>
    [[nodiscard]] bool try_emplace(Args&&... args) {
        std::scoped_lock lock(mutex_);
        if (closed_ || values_.size() >= capacity_) {
            return false;
        }
        values_.emplace_back(std::forward<Args>(args)...);
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] bool wait_push(T value) {
        std::unique_lock lock(mutex_);
        not_full_.wait(lock, [this] {
            return closed_ || values_.size() < capacity_;
        });
        if (closed_) {
            return false;
        }
        values_.push_back(std::move(value));
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] std::optional<T> try_pop() {
        std::scoped_lock lock(mutex_);
        if (values_.empty()) {
            return std::nullopt;
        }
        T value = std::move(values_.front());
        values_.pop_front();
        not_full_.notify_one();
        return value;
    }

    [[nodiscard]] std::optional<T> wait_pop() {
        std::unique_lock lock(mutex_);
        not_empty_.wait(lock, [this] {
            return closed_ || !values_.empty();
        });
        if (values_.empty()) {
            return std::nullopt;
        }
        T value = std::move(values_.front());
        values_.pop_front();
        not_full_.notify_one();
        return value;
    }

    void close() noexcept {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    [[nodiscard]] std::size_t size() const {
        std::scoped_lock lock(mutex_);
        return values_.size();
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] bool closed() const {
        std::scoped_lock lock(mutex_);
        return closed_;
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    detail::QueueRing<T> values_;
    bool closed_{};
};

// Critical work has independent reserved capacity and is always selected
// before ordinary work. Blocking insertion is used for health invalidations
// and queries that have no saturation result in their public API.
template <typename T>
class BoundedPriorityIngressQueue {
public:
    BoundedPriorityIngressQueue(
        const std::size_t normal_capacity,
        const std::size_t critical_capacity)
        : normal_capacity_(normal_capacity),
          critical_capacity_(critical_capacity),
          normal_(normal_capacity),
          critical_(critical_capacity) {
        if (normal_capacity_ == 0U || critical_capacity_ == 0U) {
            throw std::invalid_argument("both ingress capacities must be positive");
        }
    }

    [[nodiscard]] bool try_push_normal(T value) {
        std::scoped_lock lock(mutex_);
        if (closed_ || normal_.size() >= normal_capacity_) {
            return false;
        }
        normal_.push_back(std::move(value));
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] bool wait_push_normal(T value) {
        std::unique_lock lock(mutex_);
        not_full_.wait(lock, [this] {
            return closed_ || normal_.size() < normal_capacity_;
        });
        if (closed_) {
            return false;
        }
        normal_.push_back(std::move(value));
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] bool wait_push_critical(T value) {
        std::unique_lock lock(mutex_);
        not_full_.wait(lock, [this] {
            return closed_ || critical_.size() < critical_capacity_;
        });
        if (closed_) {
            return false;
        }
        critical_.push_back(std::move(value));
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] std::optional<T> wait_pop() {
        std::unique_lock lock(mutex_);
        not_empty_.wait(lock, [this] {
            return closed_ || !critical_.empty() || !normal_.empty();
        });
        if (critical_.empty() && normal_.empty()) {
            return std::nullopt;
        }
        auto& lane = critical_.empty() ? normal_ : critical_;
        T value = std::move(lane.front());
        lane.pop_front();
        not_full_.notify_all();
        return value;
    }

    void close() noexcept {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    [[nodiscard]] std::size_t pending_normal() const {
        std::scoped_lock lock(mutex_);
        return normal_.size();
    }

    [[nodiscard]] std::size_t pending_critical() const {
        std::scoped_lock lock(mutex_);
        return critical_.size();
    }

private:
    const std::size_t normal_capacity_;
    const std::size_t critical_capacity_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    detail::QueueRing<T> normal_;
    detail::QueueRing<T> critical_;
    bool closed_{};
};

// A permit remains held until the coordinator finishes the venue request, so
// queued plus currently executing work cannot exceed the configured capacity.
class CapacityGate final {
public:
    explicit CapacityGate(const std::size_t capacity) : capacity_(capacity) {
        if (capacity_ == 0U) {
            throw std::invalid_argument("capacity gate must have positive capacity");
        }
    }

    [[nodiscard]] bool try_acquire() {
        std::scoped_lock lock(mutex_);
        if (closed_ || used_ >= capacity_) {
            return false;
        }
        ++used_;
        return true;
    }

    [[nodiscard]] bool wait_acquire() {
        std::unique_lock lock(mutex_);
        available_.wait(lock, [this] {
            return closed_ || used_ < capacity_;
        });
        if (closed_) {
            return false;
        }
        ++used_;
        return true;
    }

    void release() noexcept {
        std::scoped_lock lock(mutex_);
        if (used_ != 0U) {
            --used_;
            available_.notify_one();
        }
    }

    void close() noexcept {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        available_.notify_all();
    }

    [[nodiscard]] std::size_t used() const {
        std::scoped_lock lock(mutex_);
        return used_;
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable available_;
    std::size_t used_{};
    bool closed_{};
};

template <typename T>
class PriorityEgressQueue {
public:
    struct Head {
        const PriorityEgressQueue* queue;
        EgressClass lane;
        std::uint64_t generation;
        T value;
    };

    class NormalReservation {
    public:
        NormalReservation() = default;
        NormalReservation(const NormalReservation&) = delete;
        NormalReservation& operator=(const NormalReservation&) = delete;

        NormalReservation(NormalReservation&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              generation_(std::exchange(other.generation_, 0U)) {}

        NormalReservation& operator=(NormalReservation&& other) noexcept {
            if (this != &other) {
                release();
                owner_ = std::exchange(other.owner_, nullptr);
                generation_ = std::exchange(other.generation_, 0U);
            }
            return *this;
        }

        ~NormalReservation() {
            release();
        }

        [[nodiscard]] bool valid() const noexcept {
            return owner_ != nullptr;
        }

    private:
        friend class PriorityEgressQueue;

        NormalReservation(PriorityEgressQueue* owner, const std::uint64_t generation)
            : owner_(owner), generation_(generation) {}

        void release() noexcept {
            if (owner_ != nullptr) {
                owner_->release_reservation(generation_);
                owner_ = nullptr;
                generation_ = 0U;
            }
        }

        PriorityEgressQueue* owner_{nullptr};
        std::uint64_t generation_{0U};
    };

    PriorityEgressQueue(
        const std::size_t cancel_capacity,
        const std::size_t normal_capacity)
        : cancel_capacity_(cancel_capacity), normal_capacity_(normal_capacity),
          cancel_(cancel_capacity), normal_(normal_capacity) {
        if (cancel_capacity_ == 0U || normal_capacity_ == 0U) {
            throw std::invalid_argument("both egress capacities must be positive");
        }
    }

    [[nodiscard]] std::optional<NormalReservation> try_reserve_normal() {
        std::scoped_lock lock(mutex_);
        if (normal_.size() + normal_reservations_ >= normal_capacity_) {
            return std::nullopt;
        }
        ++normal_reservations_;
        ++reservation_generation_;
        return NormalReservation(this, reservation_generation_);
    }

    [[nodiscard]] bool commit(NormalReservation&& reservation, T value) {
        std::scoped_lock lock(mutex_);
        if (reservation.owner_ != this || normal_reservations_ == 0U) {
            return false;
        }
        normal_.push_back(std::move(value));
        --normal_reservations_;
        reservation.owner_ = nullptr;
        reservation.generation_ = 0U;
        return true;
    }

    [[nodiscard]] bool try_push_cancel(T value) {
        std::scoped_lock lock(mutex_);
        if (cancel_.size() >= cancel_capacity_) {
            return false;
        }
        cancel_.push_back(std::move(value));
        return true;
    }

    // Peek leaves the head and its credit in place while dispatch is committed.
    // The generation prevents an old authorization from removing a later head.
    [[nodiscard]] std::optional<Head> try_peek() const {
        std::scoped_lock lock(mutex_);
        if (!cancel_.empty()) {
            return Head{this, EgressClass::cancel_or_risk_off, cancel_generation_, cancel_.front()};
        }
        if (!normal_.empty()) {
            return Head{this, EgressClass::new_or_replacement, normal_generation_, normal_.front()};
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Head> try_peek_cancel() const {
        std::scoped_lock lock(mutex_);
        if (!cancel_.empty()) {
            return Head{this, EgressClass::cancel_or_risk_off, cancel_generation_, cancel_.front()};
        }
        return std::nullopt;
    }

    [[nodiscard]] bool consume(const Head& head) {
        std::scoped_lock lock(mutex_);
        if (head.queue != this) return false;
        const bool cancel = head.lane == EgressClass::cancel_or_risk_off;
        auto& lane = cancel ? cancel_ : normal_;
        auto& generation = cancel ? cancel_generation_ : normal_generation_;
        if (lane.empty() || generation != head.generation) return false;
        lane.pop_front();
        ++generation;
        return true;
    }

    [[nodiscard]] std::optional<std::pair<EgressClass, T>> try_pop() {
        std::scoped_lock lock(mutex_);
        if (!cancel_.empty()) {
            T value = std::move(cancel_.front());
            cancel_.pop_front();
            ++cancel_generation_;
            return std::pair{EgressClass::cancel_or_risk_off, std::move(value)};
        }
        if (!normal_.empty()) {
            T value = std::move(normal_.front());
            normal_.pop_front();
            ++normal_generation_;
            return std::pair{EgressClass::new_or_replacement, std::move(value)};
        }
        return std::nullopt;
    }

    [[nodiscard]] bool normal_has_capacity() const {
        std::scoped_lock lock(mutex_);
        return normal_.size() + normal_reservations_ < normal_capacity_;
    }

    [[nodiscard]] bool cancel_has_capacity(const std::size_t required = 1U) const {
        std::scoped_lock lock(mutex_);
        return required <= cancel_capacity_ - cancel_.size();
    }

    [[nodiscard]] std::size_t pending_cancel() const {
        std::scoped_lock lock(mutex_);
        return cancel_.size();
    }

    [[nodiscard]] std::size_t pending_normal() const {
        std::scoped_lock lock(mutex_);
        return normal_.size();
    }

    [[nodiscard]] std::size_t reserved_normal() const {
        std::scoped_lock lock(mutex_);
        return normal_reservations_;
    }

    [[nodiscard]] std::pair<std::size_t, std::size_t> available_credits() const {
        std::scoped_lock lock(mutex_);
        return {normal_capacity_ - normal_.size() - normal_reservations_, cancel_capacity_ - cancel_.size()};
    }

private:
    void release_reservation(const std::uint64_t generation) noexcept {
        std::scoped_lock lock(mutex_);
        if (generation != 0U && normal_reservations_ != 0U) {
            --normal_reservations_;
        }
    }

    const std::size_t cancel_capacity_;
    const std::size_t normal_capacity_;
    mutable std::mutex mutex_;
    detail::QueueRing<T> cancel_;
    detail::QueueRing<T> normal_;
    std::size_t normal_reservations_{};
    std::uint64_t reservation_generation_{};
    std::uint64_t normal_generation_{};
    std::uint64_t cancel_generation_{};
};

}  // namespace sorx::runtime
