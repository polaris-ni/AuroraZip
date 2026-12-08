#pragma once

/// @file az/crypto/password.h
/// @brief The engine's only secret-carrying type (05 §4, invariant I-4).
///
/// A password never travels as `std::string`. Engine APIs take a `PasswordRef` (a
/// non-owning pointer), a container reads the bytes only while the call is in flight, and
/// the value type below owns the storage:
///  - zeroed on every release (`clear`, reassign, destruction);
///  - page-locked best effort, so the bytes are less likely to reach the page file;
///  - non-copyable and non-movable, so a second copy of the secret cannot appear by
///    accident -- a `shared_ptr<SecureBuffer>` shares this one buffer, it does not
///    duplicate the bytes;
///  - not convertible to any text type and not streamable, so the five forbidden egress
///    points (log / event stream / journal / serialization / dump) fail to compile
///    instead of relying on a masking convention. `az::log::Logger` additionally deletes
///    the overload that would accept one, and `JobSpec::to_json()` never emits it.
///
/// The bytes are opaque: there is no `text()`, no `operator<<` and no formatter hook. A
/// KDF consumes `bytes()`; everything else can only ask for the size.

#include <cstddef>
#include <memory>
#include <span>
#include <string_view>

namespace az {

namespace crypto {

/// @brief Overwrite a byte range with zeros in a way the optimizer may not drop.
///
/// Used by `SecureBuffer` and, later, by key material that lives outside it (AES keys in
/// T2.1). Windows uses `SecureZeroMemory`; POSIX uses a volatile store loop, which the
/// compiler is not allowed to elide.
/// @param data Start of the range; a null pointer with `size == 0` is a no-op.
/// @param size Byte count.
void secure_wipe(void *data, std::size_t size) noexcept;

}  // namespace crypto

/// @brief Secret byte buffer for passwords and key material (05 §4, TASK.md T2.3).
///
/// Construction copies the caller's bytes once; after that the buffer is immutable from
/// the outside. `assign()` replaces the contents in place (old bytes are wiped before the
/// storage is reused). Instances are not thread-safe for concurrent `assign`, which is
/// the same contract as any other value type in the engine: build it on the host thread,
/// then hand it out read-only.
class SecureBuffer {
  public:
    /// @brief Empty buffer ("a password is supplied but it is empty").
    SecureBuffer();

    /// @brief Copy `text` in as raw password bytes.
    /// @param text Bytes to keep; embedded NULs are preserved (a password is a byte string,
    ///        not a C string). The caller keeps ownership of `text`.
    explicit SecureBuffer(std::string_view text);

    /// @brief Wipe and release the storage.
    ~SecureBuffer();

    SecureBuffer(const SecureBuffer &) = delete;
    auto operator=(const SecureBuffer &) -> SecureBuffer & = delete;
    SecureBuffer(SecureBuffer &&) = delete;
    auto operator=(SecureBuffer &&) -> SecureBuffer & = delete;

    /// @brief Number of secret bytes.
    /// @return Byte count; 0 for an empty buffer.
    [[nodiscard]] auto size() const noexcept -> std::size_t;

    /// @brief Whether no bytes are held.
    /// @return true when `size() == 0`.
    [[nodiscard]] auto empty() const noexcept -> bool;

    /// @brief Read-only view of the secret bytes, valid while the buffer lives.
    /// @return Span over the bytes; the storage stays owned by this buffer.
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte>;

    /// @brief Whether the storage is page-locked right now (diagnostics only).
    ///
    /// Locking is best effort: it fails on a tight working-set quota or when `mlock`
    /// needs privileges the process does not have. A false result never weakens the
    /// zero-on-release guarantee.
    /// @return true when the current storage is locked in RAM.
    [[nodiscard]] auto page_locked() const noexcept -> bool;

    /// @brief Replace the contents, wiping the previous bytes first.
    /// @param text New secret bytes; the buffer keeps its own copy.
    void assign(std::string_view text);

    /// @brief Wipe the contents and keep the buffer usable (size becomes 0).
    void clear() noexcept;

  private:
    /// @brief Platform-specific storage (defined in the implementation file).
    struct Impl;

    std::unique_ptr<Impl> impl_;
};

/// @brief Non-owning password handle as accepted by engine APIs (05 §4).
///
/// Null means "no password supplied". Callers keep ownership; the engine reads the bytes
/// only while the call is in flight.
using PasswordRef = const SecureBuffer *;

}  // namespace az
