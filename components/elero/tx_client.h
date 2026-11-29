#pragma once

#include <atomic>
#include <cstdint>

namespace esphome::elero {

/// Interface for components that want to transmit via the Elero hub.
///
/// Components that need to send RF commands implement this interface to receive
/// asynchronous TX completion notifications. This enables non-blocking transmission
/// where the hub arbitrates access to the shared CC1101 radio.
///
/// Ownership model:
/// - A TxClient calls Elero::request_tx() to request transmission
/// - If granted (returns true), the client becomes the "owner" of the TX
/// - The hub delivers completion with the attempt ID captured at submission
/// - Invalidated or already-delivered attempts cannot notify the client
/// - Driver FSMs own hardware timeouts; waiting for queue capacity is not a retry
///
/// Thread safety:
/// - Core 1 owns the client. The radio task checks only its atomic attempt ID.
/// - Callbacks are never called from ISR context
/// - Re-entrancy: on_tx_complete() may call request_tx() for a new transmission
class TxClient {
 public:
  virtual ~TxClient() = default;

  // Non-copyable, non-movable (prevent slicing, pointers are used for callbacks)
  TxClient(const TxClient &) = delete;
  TxClient &operator=(const TxClient &) = delete;
  TxClient(TxClient &&) = delete;
  TxClient &operator=(TxClient &&) = delete;

  /// Begin, invalidate and deliver on Core 1. Clients must outlive queued work.
  uint32_t begin_tx_attempt() { return ++this->tx_attempt_; }
  void invalidate_tx_attempt() { ++this->tx_attempt_; }
  bool is_current_tx_attempt(uint32_t attempt) const { return this->tx_attempt_.load() == attempt; }
  /// Expiry for queued work, captured by the hub as request data at queue time
  /// (Core 1). The radio task enforces it without calling into the client.
  /// @return true when a deadline applies (not_after_ms is set)
  virtual bool tx_deadline(uint32_t &not_after_ms) const { return false; }
  /// Air time of this client's latest successful transmission, written by the
  /// hub before the completion callback. Correlation decisions must use this
  /// event time, never the callback's processing time.
  uint32_t last_aired_ms_{0};
  void complete_tx_attempt(uint32_t attempt, bool success) {
    if (!this->is_current_tx_attempt(attempt)) return;
    this->invalidate_tx_attempt();  // Consume before invoking a reentrant callback.
    this->on_tx_complete(success);
  }

  /// Called for the current, non-invalidated TX attempt.
  ///
  /// Cancellation invalidates outstanding attempts. Hardware timeouts arrive
  /// as failed completions; queue waiting has no separate client-side timeout.
  ///
  /// @param success true if transmission succeeded (packet sent, FIFO empty),
  ///                false on timeout, hardware error, or abort
  virtual void on_tx_complete(bool success) = 0;

 protected:
  // Only derived classes can construct
  TxClient() = default;

 private:
  std::atomic<uint32_t> tx_attempt_{0};
};

}  // namespace esphome::elero
