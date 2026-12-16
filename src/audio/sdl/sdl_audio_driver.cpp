/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <rex/platform.h>
#include <SDL3/SDL.h>

#include "audio_output_fallback.h"

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_DOUBLE(audio_stereo_fold_gain_db, 0.0, "Audio",
                      "Extra gain in dB on the 5.1 -> stereo fold, which is normalised to 0.586 "
                      "(-4.6 dB) so it can't clip. +4.6 undoes that, to match a console's stereo "
                      "level; a soft limiter then rounds off the peaks. 0 = the normalised fold "
                      "(default). Stereo devices only; -12 to +12")
    .range(-12.0, 12.0);

REXCVAR_DEFINE_STRING(audio_output_channels, "auto", "Audio",
                      "How the game's 5.1 mix reaches the audio device: auto = folded to stereo "
                      "for a device of 2 channels or fewer, 5.1 otherwise (default); stereo = "
                      "always the stereo fold, for a device that reports surround but plays only "
                      "its front pair (a 7.1 headset with virtual surround off, TV speakers over "
                      "HDMI), which otherwise loses the centre (dialogue) and the rears; surround "
                      "= always 5.1, any downmix left to SDL. Takes effect when the output opens")
    .allowed({"auto", "stereo", "surround"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(audio_channel_meter_log, false, "Audio",
                    "Log guest 5.1 and actual converted output RMS/peak dBFS about every 100 ms, "
                    "after gain and limiting, before audio_mute. Diagnostics only; default off");

namespace rex::audio::sdl {

namespace {
void LogChannelMeter(const ChannelMeter& meter, uint32_t frequency, bool muted) {
  std::string guest_rms, guest_peak, output_rms, output_peak;
  for (size_t channel = 0; channel < size_t(6 + meter.output_channels()); ++channel) {
    auto& rms = channel < 6 ? guest_rms : output_rms;
    auto& peak = channel < 6 ? guest_peak : output_peak;
    rms += fmt::format("{}{:5.1f}", rms.empty() ? "" : " ",
                       ChannelMeter::RmsDb(meter.mean_square(channel)));
    peak += fmt::format("{}{:5.1f}", peak.empty() ? "" : " ",
                        ChannelMeter::PeakDb(meter.peak(channel)));
  }
  REXAPU_INFO(
      "audio_meter: {:.2f} ms | guest FL FR FC LFE BL BR: RMS [{}], peak [{}] dBFS | "
      "output {} ch: RMS [{}], peak [{}] dBFS (before mute; audio_mute {})",
      double(meter.samples()) * 1000.0 / frequency, guest_rms, guest_peak, meter.output_channels(),
      output_rms, output_peak, muted);
}
}  // namespace

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

bool SDLAudioDriver::Initialize() {
  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
#if !REX_PLATFORM_WIN32
  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, kDevicePeriodFrames);
#endif

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError());
    return false;
  }
  sdl_initialized_ = true;

  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  SDL_AudioSpec device_spec = {};
  desired_spec.channels =
      OpenChannels(REXCVAR_GET(audio_output_channels), frame_channels_,
                   SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &device_spec, NULL)
                       ? device_spec.channels
                       : 0);
  sdl_device_channels_ = uint8_t(desired_spec.channels);
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError());
    return false;
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}", SDL_GetError());
    return false;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  // audio_output_channels picks the stereo fold or 5.1 (SubmittedChannels).
  if (SubmittedChannels(REXCVAR_GET(audio_output_channels), obtained_spec.channels) == 2) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    desired_spec.channels = 2;
    sdl_device_channels_ = 2;
    sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                            SDLCallback, this);
    if (!sdl_stream_) {
      REXAPU_ERROR("SDL_OpenAudioDeviceStream() stereo fallback failed: {}", SDL_GetError());
      return false;
    }
    sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
    if (!sdl_device) {
      REXAPU_ERROR("SDL_GetAudioStreamDevice() failed after stereo fallback: {}", SDL_GetError());
      return false;
    }
  }

  // The endpoint layout decides which mix the callback runs, and it is the
  // first thing worth knowing when a report says the balance is wrong on one
  // speaker setup and right on another.
  const char* device_name = SDL_GetAudioDeviceName(sdl_device);
  REXAPU_INFO("audio endpoint '{}': {} ch, {} Hz, format 0x{:04X}; submitting {} ch "
              "(audio_output_channels {})",
              device_name ? device_name : "?", obtained_spec.channels, obtained_spec.freq,
              static_cast<uint32_t>(obtained_spec.format), static_cast<int>(sdl_device_channels_),
              REXCVAR_GET(audio_output_channels));

  if (!SDL_ResumeAudioDevice(sdl_device)) {
    REXAPU_ERROR("SDL_ResumeAudioDevice() failed: {}", SDL_GetError());
    return false;
  }

  return true;
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[frame_samples_];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 frames_queued_.size() + 1);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
}

void SDLAudioDriver::Shutdown() {
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (sdl_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  // Snapshot once. A change mid-callback would split the frame across two mixes.
  const StereoFold fold = GetStereoFold();
  const SurroundMix mix = GetSurroundMix();
  const float gain = GetOutputGain();
  const double fold_gain_db = std::clamp(REXCVAR_GET(audio_stereo_fold_gain_db), -12.0, 12.0);
  const float fold_gain = static_cast<float>(std::pow(10.0, fold_gain_db / 20.0));
  const bool meter_enabled = REXCVAR_GET(audio_channel_meter_log);
  if (meter_enabled != driver->channel_meter_enabled_) {
    driver->channel_meter_.Reset();
    driver->channel_meter_enabled_ = meter_enabled;
  }
  while (additional_amount > 0) {
    static uint32_t sdl_callback_count = 0;
    std::unique_lock<std::mutex> guard(driver->frames_mutex_);
    if (driver->frames_queued_.empty()) {
      if (sdl_callback_count < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
        sdl_callback_count++;
      }
      std::memset(data, 0, len);
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      auto buffer = driver->frames_queued_.front();
      driver->frames_queued_.pop();
      const bool muted = REXCVAR_GET(audio_mute);
      if (!muted || meter_enabled) {
        switch (driver->sdl_device_channels_) {
          case 2:
            if (fold_gain_db != 0.0) {
              conversion::sequential_6_BE_to_interleaved_2_LE_limited(
                  data, buffer, channel_samples_, fold, gain * fold_gain);
            } else {
              conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_,
                                                              fold, gain);
            }
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_, mix,
                                                            gain);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
      }
      if (meter_enabled &&
          driver->channel_meter_.AddFrame(std::span(buffer, frame_samples_),
                                          std::span(data, sample_count),
                                          driver->sdl_device_channels_) &&
          driver->channel_meter_.samples() >= frame_frequency_ / 10) {
        LogChannelMeter(driver->channel_meter_, frame_frequency_, muted);
        driver->channel_meter_.Reset();
      }
      if (muted)
        std::memset(data, 0, len);
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        driver->frames_unused_.push(buffer);
        break;
      }
      driver->frames_unused_.push(buffer);

      auto ret = driver->semaphore_->Release(1, nullptr);
      assert_true(ret);
      additional_amount -= len;
    }
  }
  SDL_stack_free(data);
}

}  // namespace rex::audio::sdl
