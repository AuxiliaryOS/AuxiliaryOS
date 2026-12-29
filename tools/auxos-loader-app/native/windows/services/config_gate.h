// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "context.h"
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace droidvm {
// Shared by configuration services, fixed-view creation and VM admission.
// No mutex is held while domain code runs. Unrelated calls fail promptly once
// a transaction starts draining; sub-operations that already hold a live
// Admission on the same gate may explicitly derive a child admission so the
// in-flight operation can finish cleanly before the transaction proceeds.
class ConfigurationGate : public std::enable_shared_from_this<ConfigurationGate> {
public:
    class Admission {
    public:
        Admission() = default;
        Admission(Admission&& other) noexcept : gate_(std::move(other.gate_)) {}
        Admission& operator=(Admission&& other) noexcept {
            if (this == &other) return *this;
            release();
            gate_ = std::move(other.gate_);
            return *this;
        }
        Admission(const Admission&) = delete;
        Admission& operator=(const Admission&) = delete;
        ~Admission() { release(); }
        explicit operator bool() const noexcept { return static_cast<bool>(gate_); }
        bool belongs_to(const std::shared_ptr<ConfigurationGate>& gate) const noexcept {
            return gate && gate_ == gate;
        }
        // Derive a nested admission on the same gate while this admission is live.
        // Because transaction() waits for active_ to reach 0, deriving while
        // holding a live Admission cannot deadlock and succeeds while draining.
        Admission derive() const {
            if (!gate_) return {};
            std::lock_guard lock(gate_->mutex_);
            if (gate_->failed_)
                throw ServiceError(ErrorCode::unavailable, "Configuration transaction active or recovery required");
            ++gate_->active_;
            return Admission(gate_);
        }
    private:
        friend class ConfigurationGate;
        explicit Admission(std::shared_ptr<ConfigurationGate> gate) : gate_(std::move(gate)) {}
        void release() noexcept {
            if (!gate_) return;
            std::lock_guard lock(gate_->mutex_);
            --gate_->active_;
            gate_->ready_.notify_all();
            gate_.reset();
        }
        std::shared_ptr<ConfigurationGate> gate_;
    };
    class Transaction {
    public:
        Transaction(Transaction&& other) noexcept : gate_(std::move(other.gate_)) {}
        Transaction(const Transaction&) = delete;
        ~Transaction() {
            if (!gate_) return;
            std::lock_guard lock(gate_->mutex_);
            gate_->exclusive_ = false; gate_->ready_.notify_all();
        }
        // Only restore after durable recovery AND coherent domain publication.
        void require_recovery() { std::lock_guard lock(gate_->mutex_); gate_->failed_ = true; }
        void recovered() { std::lock_guard lock(gate_->mutex_); gate_->failed_ = false; }
        void require_available() {
            std::lock_guard lock(gate_->mutex_);
            if (gate_->failed_) throw ServiceError(ErrorCode::unavailable, "Configuration recovery required");
        }
    private:
        friend class ConfigurationGate;
        explicit Transaction(std::shared_ptr<ConfigurationGate> gate) : gate_(std::move(gate)) {}
        std::shared_ptr<ConfigurationGate> gate_;
    };
    static Admission enter(const std::shared_ptr<ConfigurationGate>& gate,
                           const Admission* parent = nullptr) {
        if (!gate) return {};
        if (parent && parent->belongs_to(gate)) return parent->derive();
        std::lock_guard lock(gate->mutex_);
        if (gate->exclusive_ || gate->failed_)
            throw ServiceError(ErrorCode::unavailable, "Configuration transaction active or recovery required");
        ++gate->active_;
        return Admission(gate);
    }
    // For work nobody can repeat by hand, such as a guest's restart: lets a transaction
    // in progress finish first. Call it without any domain lock, a transaction may need it.
    static Admission enter_when_free(const std::shared_ptr<ConfigurationGate>& gate, std::chrono::milliseconds limit) {
        if (!gate) return {};
        std::unique_lock lock(gate->mutex_);
        gate->ready_.wait_for(lock, limit, [&] { return !gate->exclusive_ || gate->failed_; });
        if (gate->exclusive_ || gate->failed_)
            throw ServiceError(ErrorCode::unavailable, "Configuration transaction active or recovery required");
        ++gate->active_;
        return Admission(gate);
    }
    // Coordinator-only worker operation. Do not call while holding an admission
    // or any domain lock: drain those operations BEFORE acquiring domain locks.
    Transaction transaction() {
        auto self = shared_from_this();
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return !exclusive_; });
        exclusive_ = true;
        ready_.wait(lock, [&] { return active_ == 0; });
        return Transaction(std::move(self));
    }
    bool recovery_required() const {
        std::lock_guard lock(mutex_);
        return failed_;
    }
private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    size_t active_ = 0;
    bool exclusive_ = false, failed_ = false;
};
}
