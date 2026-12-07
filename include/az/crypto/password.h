#pragma once

/// @file az/crypto/password.h
/// @brief Password reference type used by every container entry point (05 §4).
///
/// The engine only ever passes a *reference* to password storage and never copies it,
/// so no container, task or event can hold a secret beyond the caller's lifetime. The
/// value type itself -- zero-on-scope-exit buffers, optional page locking, and the five
/// forbidden egress points -- lands with TASK.md T2.3 (05 §4, invariant I-4). This
/// header deliberately declares only what the container interfaces need today.

namespace az {

/// @brief Secret byte buffer for passwords and key material (T2.3).
///
/// Intentionally incomplete here: code outside the crypto module can hold a
/// `PasswordRef` but cannot fabricate, copy or serialize a buffer, which is what keeps
/// the "password never reaches log/event/journal/serialization/dump" rule mechanical
/// rather than conventional.
class SecureBuffer;

/// @brief Non-owning password handle as accepted by engine APIs (05 §4).
///
/// Null means "no password supplied". Callers keep ownership; the engine reads the
/// bytes only while the call is in flight.
using PasswordRef = const SecureBuffer *;

}  // namespace az
