/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/audio_system.h"

#include <chrono>

#include "xenia/base/platform.h"

#include <limits>

#if XE_PLATFORM_ANDROID
#include <dirent.h>
#include <sys/resource.h>
#include <cerrno>
#include <dlfcn.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#endif

#include "xenia/apu/apu_flags.h"
#include "xenia/apu/audio_driver.h"
#include "xenia/apu/audio_pump.h"
#include "xenia/apu/nop_audio_driver.h"
#include "xenia/apu/xma_decoder.h"
#include "xenia/base/assert.h"
#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/base/ring_buffer.h"
#include "xenia/base/string_buffer.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"

// As with normal Microsoft, there are like twelve different ways to access
// the audio APIs. Early games use XMA*() methods almost exclusively to touch
// decoders. Later games use XAudio*() and direct memory writes to the XMA
// structures (as opposed to the XMA* calls), meaning that we have to support
// both.
//
// For ease of implementation, most audio related processing is handled in
// AudioSystem, and the functions here call off to it.
// The XMA*() functions just manipulate the audio system in the guest context
// and let the normal AudioSystem handling take it, to prevent duplicate
// implementations. They can be found in xboxkrnl_audio_xma.cc

DEFINE_uint32(apu_max_queued_frames, 8,
              "Maximum number of audio frames to buffer. Each adds about 5 ms "
              "of audio delay, 32 ms in total at the default of 8. Lowering "
              "this value makes crackling more likely. Value range: [4-64]",
              "APU");
UPDATE_from_uint32(apu_max_queued_frames, 2024, 8, 31, 20, 64);

DEFINE_bool(
    apu_performance_hint, true,
    "Android: register an ADPF performance hint session over the guest CPU, "
    "audio and XMA threads, and report each audio pump's work against its "
    "5.33 ms deadline, so the power HAL holds clocks for the game instead of "
    "parking cores below what it needs.",
    "APU");

namespace xe {
namespace apu {

#if XE_PLATFORM_ANDROID
namespace {
// apu_performance_hint, ported from Xendroid+. Reporting pump duration against
// the block deadline is the unprivileged way to stop a power profile parking
// cores below what the guest needs. dlsym'd: ADPF is API 33+.
class AudioPerformanceHint {
 public:
  ~AudioPerformanceHint() {
    // The core can be unloaded and loaded again in one process.
    if (session_ && close_) {
      close_(session_);
    }
  }
  void ReportPump(uint64_t actual_us) {
    if (state_ == State::kDisabled) {
      return;
    }
    if (state_ == State::kUninitialized) {
      Initialize();
      if (state_ == State::kDisabled) {
        return;
      }
    }
    report_(session_, static_cast<int64_t>(actual_us) * 1000);
  }

 private:
  enum class State { kUninitialized, kActive, kDisabled };

  void Initialize() {
    state_ = State::kDisabled;
    if (!cvars::apu_performance_hint) {
      return;
    }
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
    if (!lib) {
      return;
    }
    auto get_manager = reinterpret_cast<void* (*)()>(
        dlsym(lib, "APerformanceHint_getManager"));
    auto create_session =
        reinterpret_cast<void* (*)(void*, const int32_t*, size_t, int64_t)>(
            dlsym(lib, "APerformanceHint_createSession"));
    report_ = reinterpret_cast<int (*)(void*, int64_t)>(
        dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    close_ = reinterpret_cast<void (*)(void*)>(
        dlsym(lib, "APerformanceHint_closeSession"));
    if (!get_manager || !create_session || !report_) {
      return;
    }
    void* manager = get_manager();
    if (!manager) {
      return;
    }
    // One thread per name, the oldest (lowest tid): a short-lived thread can
    // carry a worker's name, and a session naming a thread that has exited by
    // the time it is created fails as a whole.
    std::map<std::string, int32_t> tid_by_name;
    if (DIR* dir = opendir("/proc/self/task")) {
      while (dirent* entry = readdir(dir)) {
        int32_t tid = atoi(entry->d_name);
        if (tid <= 0) {
          continue;
        }
        char comm_path[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/self/task/%d/comm", tid);
        char comm[32] = {0};
        if (FILE* f = fopen(comm_path, "r")) {
          if (!fgets(comm, sizeof(comm), f)) {
            comm[0] = '\0';
          }
          fclose(f);
        }
        if (!strncmp(comm, "Guest CPU", 9) ||
            !strncmp(comm, "Audio Worker", 12) ||
            !strncmp(comm, "XMA Decoder", 11)) {
          auto it = tid_by_name.emplace(comm, tid).first;
          it->second = std::min(it->second, tid);
        }
      }
      closedir(dir);
    }
    std::vector<int32_t> tids;
    for (const auto& name_tid : tid_by_name) {
      tids.push_back(name_tid.second);
    }
    if (tids.empty()) {
      return;
    }
    session_ = create_session(manager, tids.data(), tids.size(),
                              AudioSystem::kAudioPumpInterval * int64_t(1000));
    if (!session_) {
      // Once more with the threads still alive.
      std::vector<int32_t> alive;
      for (int32_t tid : tids) {
        char task_path[48];
        snprintf(task_path, sizeof(task_path), "/proc/self/task/%d", tid);
        if (access(task_path, F_OK) == 0) {
          alive.push_back(tid);
        }
      }
      if (!alive.empty() && alive.size() != tids.size()) {
        tids.swap(alive);
        session_ =
            create_session(manager, tids.data(), tids.size(),
                           AudioSystem::kAudioPumpInterval * int64_t(1000));
      }
    }
    if (!session_) {
      XELOGW("AudioPerformanceHint: createSession failed ({} threads)",
             tids.size());
      return;
    }
    XELOGI("AudioPerformanceHint: session over {} threads, target {}us",
           tids.size(), AudioSystem::kAudioPumpInterval);
    state_ = State::kActive;
  }

  State state_ = State::kUninitialized;
  void* session_ = nullptr;
  int (*report_)(void*, int64_t) = nullptr;
  void (*close_)(void*) = nullptr;
};
}  // namespace
#endif  // XE_PLATFORM_ANDROID

AudioSystem::AudioSystem(cpu::Processor* processor)
    : memory_(processor->memory()),
      processor_(processor),
      worker_running_(false) {
  queued_frames_ = std::clamp(cvars::apu_max_queued_frames,
                              static_cast<uint32_t>(kMinimumQueuedFrames),
                              static_cast<uint32_t>(kMaximumQueuedFrames));
  // Hosts take about two frames at a time, so the queue needs that much room.
  lead_frames_ = queued_frames_ - 2;

  for (size_t i = 0; i < kMaximumClientCount; ++i) {
    client_semaphores_[i] =
        xe::threading::Semaphore::Create(0, kMaximumQueuedFrames);
  }
  for (float& volume : voice_category_volumes_) {
    volume = 1.0f;
  }
  pending_work_event_ = xe::threading::Event::CreateAutoResetEvent(false);
  assert_not_null(pending_work_event_);

  xma_decoder_ = std::make_unique<xe::apu::XmaDecoder>(processor_);
}

AudioSystem::~AudioSystem() {
  if (xma_decoder_) {
    xma_decoder_->Shutdown();
  }
}

X_STATUS AudioSystem::Setup(kernel::KernelState* kernel_state) {
  X_STATUS result = xma_decoder_->Setup(kernel_state);
  if (result) {
    return result;
  }

  worker_running_ = true;
  // The console runs render driver callbacks on CPU 4.
  worker_thread_ =
      kernel::object_ref<kernel::XHostThread>(new kernel::XHostThread(
          kernel_state, 128 * 1024, kernel::xboxkrnl::AffinityCpu4,
          [this]() {
            WorkerThreadMain();
            return 0;
          },
          kernel_state->GetSystemProcess()));
  worker_thread_->set_name("Audio Worker");
  worker_thread_->Create();
  // Set high priority for this thread for better pacing.
  worker_thread_->thread()->set_priority(threading::ThreadPriority::kHighest);
  return X_STATUS_SUCCESS;
}

void AudioSystem::WorkerThreadMain() {
  // Initialize driver and ringbuffer.
  Initialize();
#if XE_PLATFORM_ANDROID
  AudioPerformanceHint audio_perf_hint;
  // From Xendroid+, like the XMA decoder: XThread's priorities map to nice
  // values below the Android default, and the guest's audio callback runs
  // here on a 5.33 ms deadline.
  errno = 0;
  if (setpriority(PRIO_PROCESS, 0, -12) != 0) {
    XELOGW("Audio Worker: setpriority(-12) failed: errno {} ({})", errno,
           std::strerror(errno));
  }
#endif

  const auto query_now_us = [] {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  };

  // The host mixer finishes a client's frames on its own coarse cadence,
  // but Xenos audio subsystem operates at 5.333ms interval. Interval scales
  // inversely with guest_time_scalar.
  // We therefore pace pumps to each client's next_pump_us deadline and use
  // the semaphore only to count the frames the host has finished. Pumps due
  // while the host queue is full are skipped.
  while (worker_running_) {
    const uint64_t now = query_now_us();

    size_t client_index = kMaximumClientCount;
    uint64_t earliest_pump_us = std::numeric_limits<uint64_t>::max();
    {
      std::lock_guard<std::mutex> clients_lock(clients_mutex_);

      for (size_t i = 0; i < kMaximumClientCount; ++i) {
        if (!clients_[i].in_use ||
            clients_[i].next_pump_us >= earliest_pump_us) {
          continue;
        }
        earliest_pump_us = clients_[i].next_pump_us;
        client_index = i;
      }
    }

    // No clients yet: park until one registers or we're told to stop.
    if (client_index == kMaximumClientCount) {
      xe::threading::Wait(pending_work_event_.get());
      continue;
    }

    // Pace to kAudioIntervalSlack ahead of the deadline.
    const uint64_t wake_target_us = earliest_pump_us > kAudioIntervalSlack
                                        ? earliest_pump_us - kAudioIntervalSlack
                                        : 0;
    if (wake_target_us > now) {
      const std::chrono::milliseconds timeout((wake_target_us - now) / 1000);
      auto result = xe::threading::Wait(pending_work_event_.get(), timeout);
      if (result == xe::threading::WaitResult::kSuccess) {
        continue;
      }

      const uint64_t now_precise = query_now_us();
      if (wake_target_us > now_precise) {
        xe::threading::NanoSleepPrecise((wake_target_us - now_precise) * 1000);
      }
    }

    // UnregisterClient waits on this after clearing in_use.
    std::lock_guard<std::mutex> cb_lk(clients_[client_index].callback_mutex);

    uint32_t client_callback = 0;
    uint32_t client_callback_arg = 0;
    HostClient* host_client = nullptr;
    {
      std::lock_guard<std::mutex> clients_lock(clients_mutex_);
      ClientSlot& client = clients_[client_index];
      if (!client.in_use) {
        continue;
      }
      while (xe::threading::Wait(client_semaphores_[client_index].get(),
                                 std::chrono::milliseconds(0)) ==
             xe::threading::WaitResult::kSuccess) {
        ++client.frames_processed;
      }
      const uint32_t frames_in_queue =
          client.frames_submitted - client.frames_processed;
      const double scalar = xe::Clock::guest_time_scalar();
      const uint64_t interval_us =
          scalar > 0.0 ? static_cast<uint64_t>(kAudioPumpInterval / scalar)
                       : kAudioPumpInterval;
      client.next_pump_us = NextPumpDeadline(
          client.next_pump_us, query_now_us(), interval_us,
          client.driver->QueuesFrames() ? frames_in_queue : lead_frames_,
          lead_frames_);
      if (frames_in_queue >= queued_frames_) {
        continue;
      }
      client_callback = client.callback;
      client_callback_arg = client.wrapped_callback_arg;
      host_client = client.host_client;
    }

    if (host_client) {
      SCOPE_profile_cpu_i("apu", "xe::apu::AudioSystem->host_client");
      host_client->Pump(worker_thread_->thread_state());
    } else if (client_callback) {
      SCOPE_profile_cpu_i("apu", "xe::apu::AudioSystem->client_callback");
      uint64_t args[] = {client_callback_arg};
#if XE_PLATFORM_ANDROID
      const auto callback_start = std::chrono::steady_clock::now();
#endif
      processor_->Execute(worker_thread_->thread_state(), client_callback, args,
                          xe::countof(args));
#if XE_PLATFORM_ANDROID
      audio_perf_hint.ReportPump(uint64_t(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - callback_start)
              .count()));
#endif
    }
  }
  worker_running_ = false;

  // TODO(benvanik): call module API to kill?
}

int AudioSystem::FindFreeClient() {
  for (int i = 0; i < kMaximumClientCount; i++) {
    auto& client = clients_[i];
    if (!client.driver) {
      return i;
    }
  }

  return -1;
}

void AudioSystem::Initialize() {}

void AudioSystem::StopWorker() {
  worker_running_ = false;
  pending_work_event_->Set();
  if (worker_thread_) {
    worker_thread_->Wait(0, 0, 0, nullptr);
    worker_thread_.reset();
  }
}

void AudioSystem::Shutdown() {
  StopWorker();

  // Unregister all active clients to shut down their audio drivers before
  // the semaphores are destroyed with this AudioSystem.
  uint32_t wrapped_callback_args[kMaximumClientCount] = {};
  {
    std::lock_guard<std::mutex> clients_lock(clients_mutex_);
    for (size_t i = 0; i < kMaximumClientCount; ++i) {
      if (clients_[i].in_use) {
        DestroyDriver(clients_[i].driver);
        wrapped_callback_args[i] = clients_[i].wrapped_callback_arg;
        clients_[i].driver = nullptr;
        clients_[i].callback = 0;
        clients_[i].callback_arg = 0;
        clients_[i].wrapped_callback_arg = 0;
        clients_[i].host_client = nullptr;
        clients_[i].in_use = false;
      }
    }
  }
  // Outside clients_mutex_, as the heap takes the global lock.
  for (uint32_t wrapped_callback_arg : wrapped_callback_args) {
    if (wrapped_callback_arg) {
      memory()->SystemHeapFree(wrapped_callback_arg);
    }
  }
}

X_STATUS AudioSystem::RegisterClient(uint32_t callback, uint32_t callback_arg,
                                     size_t* out_index) {
  // Outside clients_mutex_, as the heap takes the global lock.
  uint32_t ptr = memory()->SystemHeapAlloc(0x4);
  xe::store_and_swap<uint32_t>(memory()->TranslateVirtual(ptr), callback_arg);

  X_STATUS result = AddClient(callback, callback_arg, ptr, nullptr, out_index);
  if (XFAILED(result)) {
    memory()->SystemHeapFree(ptr);
  }
  return result;
}

X_STATUS AudioSystem::RegisterHostClient(HostClient* client,
                                         size_t* out_index) {
  return AddClient(0, 0, 0, client, out_index);
}

X_STATUS AudioSystem::AddClient(uint32_t callback, uint32_t callback_arg,
                                uint32_t wrapped_callback_arg,
                                HostClient* host_client, size_t* out_index) {
  std::lock_guard<std::mutex> clients_lock(clients_mutex_);

  auto index = FindFreeClient();
  assert_true(index >= 0);
  if (index < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  AudioDriver* driver = nullptr;
  auto result =
      CreateClientDriver(index, client_semaphores_[index].get(), &driver);
  if (XFAILED(result)) {
    XELOGE("AudioSystem::RegisterClient: CreateDriver failed for index={}",
           index);
    // Take the credits back, as UnregisterClient does: left in the semaphore,
    // the next client of this slot found it full and its own release failed
    // (from Xendroid+).
    while (xe::threading::Wait(client_semaphores_[index].get(),
                               std::chrono::milliseconds(0)) ==
           xe::threading::WaitResult::kSuccess) {
    }
    return result;
  }
  assert_not_null(driver);
  XELOGI(
      "AudioSystem::RegisterClient: driver created for index={}, driver={:p}",
      index, (void*)driver);

  clients_[index].driver = driver;
  clients_[index].callback = callback;
  clients_[index].callback_arg = callback_arg;
  clients_[index].wrapped_callback_arg = wrapped_callback_arg;
  clients_[index].host_client = host_client;
  clients_[index].in_use = true;
  clients_[index].next_pump_us = 0;
  clients_[index].voice_category_change_mask = 0xFFFFFFFF;
  clients_[index].frames_submitted.store(0);
  clients_[index].frames_processed.store(0);
  clients_[index].frames_dropped.store(0);

  // Wake the worker so it re-scans and starts pacing this client immediately.
  pending_work_event_->Set();

  XELOGI("AudioSystem::RegisterClient: client {} registered successfully",
         index);

  if (out_index) {
    *out_index = index;
  }

  return X_STATUS_SUCCESS;
}

void AudioSystem::SubmitFrame(size_t index, float* samples) {
  SCOPE_profile_cpu_f("apu");

  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  assert_true(index < kMaximumClientCount);
  if (index >= kMaximumClientCount || !clients_[index].in_use ||
      !clients_[index].driver) {
    XELOGW(
        "SubmitFrame called for invalid/unregistered client index {} "
        "(in_use={}, driver={:p})",
        index, index < kMaximumClientCount ? clients_[index].in_use : false,
        index < kMaximumClientCount ? (void*)clients_[index].driver : nullptr);
    return;
  }
  clients_[index].frames_submitted++;
  (clients_[index].driver)->SubmitFrame(samples);
}

bool AudioSystem::GetClientPerformance(size_t index,
                                       ClientPerformance* out_perf) {
  if (index >= kMaximumClientCount || !out_perf) {
    return false;
  }

  if (!clients_[index].in_use) {
    return false;
  }

  out_perf->frames_submitted = clients_[index].frames_submitted.load();
  out_perf->frames_processed = clients_[index].frames_processed.load();
  out_perf->frames_dropped = clients_[index].frames_dropped.load();
  return true;
}

bool AudioSystem::SetVoiceCategoryVolume(uint32_t category, float volume) {
  if (category >= kVoiceCategoryCount) {
    return false;
  }
  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  voice_category_volumes_[category] = volume;
  for (auto& client : clients_) {
    client.voice_category_change_mask |= 1u << category;
  }
  return true;
}

bool AudioSystem::GetVoiceCategoryVolume(uint32_t category, float* out_volume) {
  if (category >= kVoiceCategoryCount) {
    return false;
  }
  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  *out_volume = voice_category_volumes_[category];
  return true;
}

bool AudioSystem::TakeVoiceCategoryChangeMask(size_t index,
                                              uint32_t* out_mask) {
  if (index >= kMaximumClientCount) {
    return false;
  }
  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  *out_mask = clients_[index].voice_category_change_mask;
  clients_[index].voice_category_change_mask = 0;
  return true;
}

void AudioSystem::UnregisterClient(size_t index) {
  SCOPE_profile_cpu_f("apu");

  // The index comes from the guest's handle, as in SubmitFrame: one out of
  // range was written outside the clients, and a client unregistered twice had
  // its null driver destroyed (the assert is gone in release builds). From
  // Xendroid+.
  if (index >= kMaximumClientCount) {
    XELOGE("AudioSystem::UnregisterClient: index {} out of range", index);
    return;
  }
  AudioDriver* driver_to_destroy;
  {
    std::lock_guard<std::mutex> clients_lock(clients_mutex_);
    if (!clients_[index].in_use) {
      XELOGW("AudioSystem::UnregisterClient: client {} is not registered",
             index);
      return;
    }
    XELOGI("AudioSystem::UnregisterClient: index={}, driver={:p}", index,
           (void*)clients_[index].driver);
    driver_to_destroy = clients_[index].driver;
    // Leak wrapped_callback_arg: in-flight callback may hold this pointer.
    clients_[index].callback = 0;
    clients_[index].callback_arg = 0;
    clients_[index].wrapped_callback_arg = 0;
    clients_[index].host_client = nullptr;
    clients_[index].in_use = false;
    clients_[index].next_pump_us = 0;
    clients_[index].frames_submitted.store(0);
    clients_[index].frames_processed.store(0);
    clients_[index].frames_dropped.store(0);
  }

  // Wait for any in-flight callback; can't hold clients_mutex_ (callback
  // re-enters).
  {
    std::lock_guard<std::mutex> lk(clients_[index].callback_mutex);
  }

  DestroyDriver(driver_to_destroy);

  // Drain the semaphore of its count.
  auto client_semaphore = client_semaphores_[index].get();
  xe::threading::WaitResult wait_result;
  do {
    wait_result =
        xe::threading::Wait(client_semaphore, std::chrono::milliseconds(0));
  } while (wait_result == xe::threading::WaitResult::kSuccess);
  assert_true(wait_result == xe::threading::WaitResult::kTimeout);

  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  clients_[index].driver = nullptr;
}

X_STATUS AudioSystem::CreateClientDriver(size_t index,
                                         xe::threading::Semaphore* semaphore,
                                         AudioDriver** out_driver) {
  *out_driver = nullptr;
  X_STATUS result = CreateDriver(index, semaphore, out_driver);
  if (result == X_STATUS_SUCCESS && *out_driver) {
    return result;
  }

  if (*out_driver) {
    DestroyDriver(*out_driver);
  }
  // The audio worker does the pacing, so the driver can release frames at once.
  *out_driver = new nop::NopAudioDriver(semaphore);
  XELOGW("APU: {} failed to create a driver for client {}; continuing silently",
         name(), index);
  return X_STATUS_SUCCESS;
}

void AudioSystem::DestroyDriver(AudioDriver* driver) {
  if (driver) {
    driver->Shutdown();
    delete driver;
  }
}

}  // namespace apu
}  // namespace xe
