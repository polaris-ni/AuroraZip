/// @file src/core/crypto/password.cpp
/// @brief SecureBuffer: page-locked, zero-on-release secret storage (05 §4, I-4).
///
/// Two platform details are deliberate:
///  - the wipe goes through `SecureZeroMemory` / a volatile store loop, because a plain
///    `memset` over memory that is about to be freed may be elided by the optimizer;
///  - page locking is best effort. A failed `VirtualLock`/`mlock` only means the bytes can
///    reach the page file; it never weakens the wipe, and callers must not treat
///    `page_locked() == false` as "the secret is unsafe to use".
///
/// The buffer keeps its allocation after `clear()` (contents zeroed, size 0) so a re-typed
/// password reuses the storage; the allocation itself is wiped again and released by the
/// destructor.

#include "az/crypto/password.h"

#include <cstring>
#include <memory>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#endif

namespace az::crypto {

void secure_wipe(void *data, std::size_t size) noexcept {
    if (data == nullptr || size == 0) {
        return;
    }
#ifdef _WIN32
    ::SecureZeroMemory(data, size);
#else
    volatile std::byte *cursor = static_cast<volatile std::byte *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        cursor[i] = std::byte{0};  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic): volatile 写是防优化清零的唯一手段，span 无法承载 volatile 语义
    }
#endif
}

namespace {

/// @brief Try to keep `size` bytes of `data` out of the page file.
/// @param data Start of the block.
/// @param size Byte count; 0 is a no-op.
/// @return true when the platform locked the range.
auto lock_pages(void *data, std::size_t size) noexcept -> bool {
#ifdef _WIN32
    return ::VirtualLock(data, size) != 0;
#elif defined(__unix__) || defined(__APPLE__)
    return ::mlock(data, size) == 0;
#else
    static_cast<void>(data);
    static_cast<void>(size);
    return false;
#endif
}

/// @brief Undo `lock_pages`; failure is irrelevant at this point.
/// @param data Start of the block.
/// @param size Byte count.
void unlock_pages(void *data, std::size_t size) noexcept {
#ifdef _WIN32
    (void)::VirtualUnlock(data, size);
#elif defined(__unix__) || defined(__APPLE__)
    (void)::munlock(data, size);
#else
    static_cast<void>(data);
    static_cast<void>(size);
#endif
}

}  // namespace

}  // namespace az::crypto

namespace az {

struct SecureBuffer::Impl {
    /// @brief Storage; allocated once at the largest size seen so far.
    std::unique_ptr<std::byte[]> data;
    /// @brief Allocated byte count (>= `size`).
    std::size_t capacity = 0;
    /// @brief Secret byte count currently exposed through `bytes()`.
    std::size_t size = 0;
    /// @brief Whether `data` is page-locked.
    bool locked = false;

    ~Impl() { release(); }

    Impl() = default;
    Impl(const Impl &) = delete;
    auto operator=(const Impl &) -> Impl & = delete;
    Impl(Impl &&) = delete;
    auto operator=(Impl &&) -> Impl & = delete;

    /// @brief Wipe every allocated byte, unlock and free the block.
    void release() noexcept {
        if (data != nullptr) {
            crypto::secure_wipe(data.get(), capacity);
            if (locked) {
                crypto::unlock_pages(data.get(), capacity);
                locked = false;
            }
            data.reset();
        }
        capacity = 0;
        size = 0;
    }

    /// @brief Zero the allocated bytes but keep the block for reuse.
    void wipe_contents() noexcept {
        crypto::secure_wipe(data.get(), capacity);
        size = 0;
    }

    /// @brief Store new bytes, wiping what was there before.
    /// @param text New secret bytes.
    void set(std::string_view text) {
        wipe_contents();
        if (text.empty()) {
            return;
        }
        if (capacity < text.size()) {
            if (data != nullptr) {
                crypto::secure_wipe(data.get(), capacity);
                if (locked) {
                    crypto::unlock_pages(data.get(), capacity);
                    locked = false;
                }
                data.reset();
                capacity = 0;
            }
            data = std::make_unique<std::byte[]>(text.size());
            capacity = text.size();
            locked = crypto::lock_pages(data.get(), capacity);
        }
        std::memcpy(data.get(), text.data(), text.size());
        size = text.size();
    }
};

SecureBuffer::SecureBuffer() : impl_(std::make_unique<Impl>()) {}

SecureBuffer::SecureBuffer(std::string_view text) : impl_(std::make_unique<Impl>()) { impl_->set(text); }

SecureBuffer::~SecureBuffer() = default;

auto SecureBuffer::size() const noexcept -> std::size_t { return impl_->size; }

auto SecureBuffer::empty() const noexcept -> bool { return impl_->size == 0; }

auto SecureBuffer::bytes() const noexcept -> std::span<const std::byte> {
    return {impl_->data.get(), impl_->size};
}

auto SecureBuffer::page_locked() const noexcept -> bool { return impl_->locked; }

void SecureBuffer::assign(std::string_view text) { impl_->set(text); }

void SecureBuffer::clear() noexcept { impl_->wipe_contents(); }

}  // namespace az
