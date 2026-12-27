/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_CLOCK_H_
#define XENIA_BASE_CLOCK_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "xenia/base/cvar.h"
#include "xenia/base/platform.h"

#if XE_ARCH_AMD64 || XE_ARCH_ARM64
#define XE_CLOCK_RAW_AVAILABLE 1
#endif

DECLARE_bool(clock_no_scaling);
DECLARE_bool(clock_source_raw);

namespace xe {

// value * num / den, rounded down, without the overflow of the product (exact
// as long as num * den fits in 64 bits, as with the reduced clock ratios).
inline uint64_t ClockMulDiv64(uint64_t value, uint64_t num, uint64_t den) {
  if (num == den) {
    return value;
  }
  return (value / den) * num + (value % den) * num / den;
}

// From Xendroid+: the guest tick count as a line over the host tick count,
// which every guest thread reads without a lock:
//
//   guest = anchor.guest + (host - anchor.host) * numerator / denominator
//
// Only a change of the line itself (rate, pause) moves the anchor. Advancing
// it at every read drops the remainder of every conversion, which slows the
// guest clock down as reads get more frequent, and counts an interval twice
// when a thread is preempted between sampling the host clock and storing it.
class GuestTickLine {
 public:
  struct Anchor {
    uint64_t host = 0;
    uint64_t guest = 0;
    uint64_t numerator = 1;
    uint64_t denominator = 1;
    bool held = false;

    uint64_t GuestTicksAt(uint64_t host_now) const {
      // A sample older than the anchor comes from a read that raced with its
      // change.
      if (held || host_now <= host) {
        return guest;
      }
      return guest + ClockMulDiv64(host_now - host, numerator, denominator);
    }

    void MoveTo(uint64_t host_now) {
      guest = GuestTicksAt(host_now);
      host = host_now;
    }
  };

  explicit GuestTickLine(const Anchor& anchor) { StoreFields(anchor); }

  // The host clock must be sampled before this call. With a sample taken after
  // it, a thread could compute a time past the one another thread has paused
  // the clock at in between, and then see it go back.
  Anchor Load() const {
    while (true) {
      const uint32_t sequence = sequence_.load(std::memory_order_acquire);
      if (!(sequence & 1)) {
        const Anchor anchor = LoadFields();
        std::atomic_thread_fence(std::memory_order_acquire);
        if (sequence_.load(std::memory_order_relaxed) == sequence) {
          return anchor;
        }
      }
      std::this_thread::yield();
    }
  }

  // Exclusive access to the anchor, published at destruction. The caller
  // serializes writers, and samples the host clock while this is alive.
  class Writer {
   public:
    explicit Writer(GuestTickLine& line)
        : anchor(line.LoadFields()), line_(line) {
      line_.sequence_.fetch_add(1, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    ~Writer() {
      line_.StoreFields(anchor);
      line_.sequence_.fetch_add(1, std::memory_order_release);
    }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    Anchor anchor;

   private:
    GuestTickLine& line_;
  };

 private:
  Anchor LoadFields() const {
    Anchor anchor;
    anchor.host = host_.load(std::memory_order_relaxed);
    anchor.guest = guest_.load(std::memory_order_relaxed);
    anchor.numerator = numerator_.load(std::memory_order_relaxed);
    anchor.denominator = denominator_.load(std::memory_order_relaxed);
    anchor.held = held_.load(std::memory_order_relaxed);
    return anchor;
  }

  void StoreFields(const Anchor& anchor) {
    host_.store(anchor.host, std::memory_order_relaxed);
    guest_.store(anchor.guest, std::memory_order_relaxed);
    numerator_.store(anchor.numerator, std::memory_order_relaxed);
    denominator_.store(anchor.denominator, std::memory_order_relaxed);
    held_.store(anchor.held, std::memory_order_relaxed);
  }

  // On a cache line of its own: written a few times a session, read by every
  // core on every guest time base read.
  alignas(64) std::atomic<uint32_t> sequence_{0};
  std::atomic<bool> held_{false};
  std::atomic<uint64_t> host_{0};
  std::atomic<uint64_t> guest_{0};
  std::atomic<uint64_t> numerator_{1};
  std::atomic<uint64_t> denominator_{1};
};

// chrono APIs in xenia/base/chrono.h are preferred

class Clock {
 public:
  // Host ticks-per-second. Generally QueryHostTickFrequency should be used.
  // Either from platform suplied time source or from hardware directly.
  static uint64_t host_tick_frequency_platform();
#if XE_CLOCK_RAW_AVAILABLE
  XE_NOINLINE
  static uint64_t host_tick_frequency_raw();
#endif
  // Host tick count. Generally QueryHostTickCount() should be used.
  static uint64_t host_tick_count_platform();
#if XE_CLOCK_RAW_AVAILABLE
  // chrispy: the way msvc was ordering the branches was causing rdtsc to be
  // speculatively executed each time the branch history was lost
  XE_NOINLINE
  static uint64_t host_tick_count_raw();
#endif

  // Queries the host tick frequency.
  static uint64_t QueryHostTickFrequency();
  // Queries the current host tick count.
  static uint64_t QueryHostTickCount();
  // Host time, in FILETIME format.
  static uint64_t QueryHostSystemTime();
  // Queries the milliseconds since the host began.
  static uint64_t QueryHostUptimeMillis();

  static uint64_t QueryHostInterruptTime();

  // Guest time scalar.
  static double guest_time_scalar();
  // Sets the guest time scalar, adjusting tick and wall clock speed.
  // Ex: 1x=normal, 2x=double speed, 1/2x=half speed.
  static void set_guest_time_scalar(double scalar);
  // Get the tick ration between host and guest including time scaling if set.
  static std::pair<uint64_t, uint64_t> guest_tick_ratio();
  // Guest ticks-per-second.
  static uint64_t guest_tick_frequency();
  // Sets the guest ticks-per-second.
  static void set_guest_tick_frequency(uint64_t frequency);

  // Queries the current guest tick count, accounting for frequency adjustment
  // and scaling.
  static uint64_t QueryGuestTickCount();

  static uint64_t* GetGuestTickCountPointer();
  // Queries the guest time, in FILETIME format, accounting for scaling.
  static uint64_t QueryGuestSystemTime();
  // Queries the milliseconds since the guest began, accounting for scaling.
  static uint32_t QueryGuestUptimeMillis();

  static uint64_t QueryGuestInterruptTime();

  // Sets the system time of the guest.
  static void SetGuestSystemTime(uint64_t system_time);

  // Stops and restarts guest time (the libretro core's pause): while paused,
  // the guest tick count and system time stand still.
  static void SetGuestClockPaused(bool paused);

  // Scales a time duration in milliseconds, from guest time.
  static uint32_t ScaleGuestDurationMillis(uint32_t guest_ms);
  // Scales a time duration in 100ns ticks like FILETIME, from guest time.
  static int64_t ScaleGuestDurationFileTime(int64_t guest_file_time);
  // Scales a time duration represented as a timeval, from guest time.
  static void ScaleGuestDurationTimeval(int32_t* tv_sec, int32_t* tv_usec);
};

}  // namespace xe

#endif  // XENIA_BASE_CLOCK_H_
