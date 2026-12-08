#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

namespace esphome::elero {

struct TxStartWindow {
  uint32_t start_ms{0};
  uint32_t duration_ms{0};

  bool expired(uint32_t now) const { return now - start_ms >= duration_ms; }
};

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
/// - The main loop owns client state. The RF task claims guarded attempts with an atomic operation.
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

  /// Begin, invalidate and deliver on the main loop. Clients outlive queued work.
  uint32_t begin_tx_attempt() {
    const uint32_t next = (tx_attempt_.load(std::memory_order_relaxed) & ~RADIO_CLAIMED) + 2;
    tx_attempt_.store(next, std::memory_order_relaxed);
    return next;
  }
  void invalidate_tx_attempt() { begin_tx_attempt(); }

  /// A client may supply a time limit and opt into cancellation before radio admission.
  virtual std::optional<TxStartWindow> tx_start_window() const { return std::nullopt; }

  /// RF task only. The atomic operation orders this claim against cancellation.
  bool claim_tx_attempt(uint32_t attempt) {
    const uint32_t claimed = attempt | RADIO_CLAIMED;
    return tx_attempt_.compare_exchange_strong(attempt, claimed, std::memory_order_relaxed);
  }

  void complete_tx_attempt(uint32_t attempt, bool success) {
    if (attempt != (tx_attempt_.load(std::memory_order_relaxed) & ~RADIO_CLAIMED)) return;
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
  static constexpr uint32_t RADIO_CLAIMED = 1;
  std::atomic<uint32_t> tx_attempt_{0};
};

}  // namespace esphome::elero
