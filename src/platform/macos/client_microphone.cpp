/**
 * @file src/platform/macos/client_microphone.cpp
 * @brief Definitions for playing client microphone audio into a Core Audio device.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>

// platform includes
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>

// local includes
#include "coreaudio_helpers.h"
#include "src/client_microphone.h"
#include "src/logging.h"
#include "src/platform/common.h"

namespace platf {
  using namespace std::literals;

  namespace {
    /**
     * @brief Read a fixed-size property.
     */
    template<class T>
    bool get_property(AudioObjectID object, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope, T &value) {
      const AudioObjectPropertyAddress address {selector, scope, kAudioObjectPropertyElementMain};
      UInt32 size = sizeof(value);
      return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) == noErr && size == sizeof(value);
    }

    std::string get_string(AudioObjectID object, AudioObjectPropertySelector selector) {
      CFStringRef string = nullptr;
      if (!get_property(object, selector, kAudioObjectPropertyScopeGlobal, string) || !string) {
        return {};
      }

      std::string result(static_cast<std::size_t>(CFStringGetMaximumSizeForEncoding(CFStringGetLength(string), kCFStringEncodingUTF8)) + 1, '\0');
      if (!CFStringGetCString(string, result.data(), static_cast<CFIndex>(result.size()), kCFStringEncodingUTF8)) {
        result.clear();
      }
      CFRelease(string);
      result.resize(std::char_traits<char>::length(result.c_str()));
      return result;
    }

    bool has_streams(AudioObjectID device, AudioObjectPropertyScope scope) {
      const AudioObjectPropertyAddress address {kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain};
      UInt32 size = 0;
      return AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) == noErr && size > 0;
    }

    AudioObjectID find_device(const std::string &uid) {
      const auto string = CFStringCreateWithCString(nullptr, uid.c_str(), kCFStringEncodingUTF8);
      if (!string) {
        return kAudioObjectUnknown;
      }

      const AudioObjectPropertyAddress address {kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      AudioObjectID device = kAudioObjectUnknown;
      UInt32 size = sizeof(device);
      const auto status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(string), &string, &size, &device);
      CFRelease(string);
      return status == noErr ? device : kAudioObjectUnknown;
    }

    /**
     * @brief Player that uses an output-only AUHAL unit.
     *
     * The unit converts to the device's sample rate. It never opens the device's input, so no microphone permission
     * is needed.
     */
    class coreaudio_mic_output_t: public mic_output_t {
    public:
      coreaudio_mic_output_t(std::string preference, std::string capture_sink):
          _preference {std::move(preference)},
          _capture_sink {std::move(capture_sink)} {
      }

      ~coreaudio_mic_output_t() override {
        close();
      }

      bool maintain() override {
        if (_unit) {
          if (is_running()) {
            return true;
          }
          close();
        }

        const auto selection = client_mic::select_device(mic_output_devices(), _preference, _capture_sink);
        if (!selection.device) {
          report("Client microphone audio is discarded: "s + selection.problem + '.');
          return false;
        }
        return open(*selection.device);
      }

      std::size_t buffered() const override {
        return _ring.size();
      }

      void write(std::span<const float> samples) override {
        _ring.write(samples);
      }

    private:
      static constexpr UInt32 CHANNELS = 2;
      static constexpr int MAX_STALLED_CHECKS = 3;

      static OSStatus render(void *context, AudioUnitRenderActionFlags *, const AudioTimeStamp *, UInt32, UInt32 frames, AudioBufferList *buffers) {
        auto *self = static_cast<coreaudio_mic_output_t *>(context);
        self->_callbacks.fetch_add(1, std::memory_order_relaxed);

        if (buffers->mNumberBuffers == 0) {
          return noErr;
        }

        auto *first = static_cast<float *>(buffers->mBuffers[0].mData);
        const auto count = std::min<std::size_t>(frames, buffers->mBuffers[0].mDataByteSize / sizeof(float));
        self->_ring.read({first, count});
        for (UInt32 i = 1; i < buffers->mNumberBuffers; ++i) {
          auto &buffer = buffers->mBuffers[i];
          std::copy_n(first, std::min<std::size_t>(count, buffer.mDataByteSize / sizeof(float)), static_cast<float *>(buffer.mData));
        }
        return noErr;
      }

      /**
       * @brief Log a problem once instead of on every check.
       */
      void report(const std::string &problem) {
        if (problem != _reported) {
          BOOST_LOG(warning) << problem;
          _reported = problem;
        }
      }

      bool is_running() {
        // The identifier changes when the device or coreaudiod comes back.
        UInt32 alive = 0;
        if (find_device(_uid) != _device || !get_property(_device, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, alive) || !alive) {
          report("The microphone device was removed. Waiting for it to return."s);
          return false;
        }

        Float64 rate = 0;
        if (get_property(_device, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, rate) && rate != _rate) {
          BOOST_LOG(info) << "The microphone device changed its sample rate to "sv << rate << " Hz."sv;
          return false;
        }

        const auto callbacks = _callbacks.load(std::memory_order_relaxed);
        _stalled_checks = callbacks == _checked_callbacks ? _stalled_checks + 1 : 0;
        _checked_callbacks = callbacks;
        if (_stalled_checks >= MAX_STALLED_CHECKS) {
          report("The microphone device stopped consuming audio. Restarting it."s);
          return false;
        }
        return true;
      }

      bool open(const mic_output_device_t &device) {
        _uid = device.uid;
        _device = find_device(device.uid);

        const auto status = start();
        if (status != noErr) {
          close();
          report("Couldn't open the microphone device '"s + device.name + "': " + ca::OSStatusToString(status));
          return false;
        }

        _reported.clear();
        BOOST_LOG(info) << "Playing client microphone audio into '"sv << device.name << "' at "sv << _rate << " Hz."sv;

        UInt32 muted = 0;
        Float32 volume = 1;
        get_property(_device, kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, muted);
        get_property(_device, kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, volume);
        if (muted || volume == 0) {
          BOOST_LOG(warning) << "'"sv << device.name << "' is muted in the macOS sound settings, so applications will record silence."sv;
        }
        return true;
      }

      OSStatus start() {
        if (_device == kAudioObjectUnknown) {
          return kAudioHardwareBadDeviceError;
        }
        if (!get_property(_device, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, _rate)) {
          return kAudioHardwareUnspecifiedError;
        }

        AudioComponentDescription description {};
        description.componentType = kAudioUnitType_Output;
        description.componentSubType = kAudioUnitSubType_HALOutput;
        description.componentManufacturer = kAudioUnitManufacturer_Apple;
        const auto component = AudioComponentFindNext(nullptr, &description);
        if (!component) {
          return kAudioHardwareUnsupportedOperationError;
        }
        if (const auto status = AudioComponentInstanceNew(component, &_unit); status != noErr) {
          _unit = nullptr;
          return status;
        }

        const auto set = [this](AudioUnitPropertyID property, AudioUnitScope scope, AudioUnitElement element, const auto &value) {
          return AudioUnitSetProperty(_unit, property, scope, element, &value, sizeof(value));
        };

        // Disable the input before choosing the device, because opening the input needs microphone permission.
        const UInt32 off = 0;
        const UInt32 on = 1;
        const UInt32 quality = kRenderQuality_High;

        AudioStreamBasicDescription format {};
        format.mSampleRate = client_mic::SAMPLE_RATE;
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags = static_cast<AudioFormatFlags>(kAudioFormatFlagsNativeFloatPacked) | kAudioFormatFlagIsNonInterleaved;
        format.mBytesPerPacket = sizeof(float);
        format.mFramesPerPacket = 1;
        format.mBytesPerFrame = sizeof(float);
        format.mChannelsPerFrame = CHANNELS;
        format.mBitsPerChannel = 8 * sizeof(float);

        const AURenderCallbackStruct callback {render, this};

        for (const auto status : {
               set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, off),
               set(kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, on),
               set(kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, _device),
               set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, format),
               set(kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, callback),
             }) {
          if (status != noErr) {
            return status;
          }
        }
        set(kAudioUnitProperty_RenderQuality, kAudioUnitScope_Global, 0, quality);

        if (const auto status = AudioUnitInitialize(_unit); status != noErr) {
          return status;
        }

        _ring.clear();
        _stalled_checks = 0;
        _checked_callbacks = _callbacks.load(std::memory_order_relaxed);
        return AudioOutputUnitStart(_unit);
      }

      void close() {
        if (_unit) {
          // Returns after the last render callback.
          AudioOutputUnitStop(_unit);
          AudioUnitUninitialize(_unit);
          AudioComponentInstanceDispose(_unit);
          _unit = nullptr;
        }
        _device = kAudioObjectUnknown;
        _ring.clear();
      }

      std::string _preference;
      std::string _capture_sink;
      std::string _reported;  ///< Last problem that was logged.

      AudioUnit _unit = nullptr;
      std::string _uid;
      AudioObjectID _device = kAudioObjectUnknown;
      Float64 _rate = 0;

      client_mic::sample_ring_t _ring;
      std::atomic<std::uint64_t> _callbacks {0};
      std::uint64_t _checked_callbacks = 0;
      int _stalled_checks = 0;
    };
  }  // namespace

  std::vector<mic_output_device_t> mic_output_devices() {
    const AudioObjectPropertyAddress address {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) != noErr) {
      return {};
    }

    std::vector<AudioObjectID> objects(size / sizeof(AudioObjectID));
    if (objects.empty() || AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, objects.data()) != noErr) {
      return {};
    }
    objects.resize(size / sizeof(AudioObjectID));

    std::vector<mic_output_device_t> devices;
    for (const auto object : objects) {
      UInt32 transport = kAudioDeviceTransportTypeUnknown;
      get_property(object, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, transport);

      mic_output_device_t device {
        get_string(object, kAudioDevicePropertyDeviceUID),
        get_string(object, kAudioObjectPropertyName),
        has_streams(object, kAudioObjectPropertyScopeOutput),
        has_streams(object, kAudioObjectPropertyScopeInput),
        transport == kAudioDeviceTransportTypeVirtual,
      };
      if (!device.uid.empty()) {
        devices.push_back(std::move(device));
      }
    }
    return devices;
  }

  std::unique_ptr<mic_output_t> mic_output(const std::string &preference, const std::string &capture_sink) {
    return std::make_unique<coreaudio_mic_output_t>(preference, capture_sink);
  }
}  // namespace platf
