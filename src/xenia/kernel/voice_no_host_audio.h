/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The libretro core's stand-ins for the SDL audio helpers of the voice
// devices (xenia/helper/sdl, which the core doesn't have: the frontend owns
// the host's audio). There's no host microphone or speaker: no device is
// found, so the headset and the USB microphone stay unplugged.

#ifndef XENIA_KERNEL_VOICE_NO_HOST_AUDIO_H_
#define XENIA_KERNEL_VOICE_NO_HOST_AUDIO_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

typedef uint32_t SDL_AudioDeviceID;
union SDL_Event {
  uint32_t type;
};
constexpr uint32_t SDL_EVENT_AUDIO_DEVICE_ADDED = 0x1100;
constexpr uint32_t SDL_EVENT_AUDIO_DEVICE_REMOVED = 0x1101;
typedef bool (*SDL_EventFilter)(void* userdata, SDL_Event* event);
inline bool SDL_AddEventWatch(SDL_EventFilter, void*) { return false; }
inline void SDL_RemoveEventWatch(SDL_EventFilter, void*) {}

namespace xe {
namespace helper {
namespace sdl {

class SDLHelper {
 public:
  static bool InitAudio() { return false; }
  static void QuitAudio() {}
  static std::vector<std::string> GetAudioDeviceNames(bool recording) {
    return {};
  }
};

class SDLMicrophone {
 public:
  static std::unique_ptr<SDLMicrophone> Create() { return nullptr; }
  SDL_AudioDeviceID FindDevice(const std::string&) { return 0; }
  bool Open(SDL_AudioDeviceID, uint32_t, std::function<void()>) {
    return false;
  }
  void Close() {}
  bool Read(int16_t*, size_t) { return false; }
};

class SDLSpeaker {
 public:
  static std::unique_ptr<SDLSpeaker> Create() { return nullptr; }
  SDL_AudioDeviceID FindDevice(const std::string&) { return 0; }
  bool Open(SDL_AudioDeviceID, uint32_t, std::function<void()>) {
    return false;
  }
  void Close() {}
  size_t GetBufferedSamples() { return 0; }
  void Write(const int16_t*, size_t, float) {}
};

}  // namespace sdl
}  // namespace helper
}  // namespace xe

#endif  // XENIA_KERNEL_VOICE_NO_HOST_AUDIO_H_
