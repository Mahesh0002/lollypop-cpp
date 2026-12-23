#pragma once
#include <atomic>
#include <memory>
namespace lollypop {
// [NEW] Cooperative cancellation shared by value (shared_ptr to flag).
class CancellationToken {
public:
    CancellationToken() : flag_(std::make_shared<std::atomic<bool>>(false)) {}
    explicit CancellationToken(std::shared_ptr<std::atomic<bool>> flag) : flag_(std::move(flag)) {}
    bool cancelled() const noexcept { return flag_ && flag_->load(std::memory_order_acquire); }
    void request_cancel() noexcept { if (flag_) flag_->store(true, std::memory_order_release); }
    bool valid() const noexcept { return static_cast<bool>(flag_); }
    std::shared_ptr<std::atomic<bool>> flag() const { return flag_; }
private:
    std::shared_ptr<std::atomic<bool>> flag_;
};
}  // namespace lollypop
