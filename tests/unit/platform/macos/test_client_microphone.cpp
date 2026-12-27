/**
 * @file tests/unit/platform/macos/test_client_microphone.cpp
 * @brief Test src/platform/macos/client_microphone.cpp.
 */

// Only compile these tests on macOS
#ifdef __APPLE__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <cmath>
  #include <cstdlib>
  #include <mutex>
  #include <numbers>
  #include <thread>

  // platform includes
  #include <CoreAudio/CoreAudio.h>

  // local includes
  #include <src/client_microphone.h>

using namespace std::literals;

namespace {
  AudioObjectID find_device(const std::string &uid) {
    const auto string = CFStringCreateWithCString(nullptr, uid.c_str(), kCFStringEncodingUTF8);
    const AudioObjectPropertyAddress address {kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(string), &string, &size, &device);
    CFRelease(string);
    return device;
  }

  /**
   * @brief Check that the device consumes what is written to it.
   */
  bool consumes(platf::mic_output_t &output) {
    const std::vector<float> silence(4800);
    output.write(silence);
    std::this_thread::sleep_for(300ms);
    return output.buffered() == 0;
  }

  /**
   * @brief Create an aggregate device that only this process can see.
   */
  AudioObjectID create_private_aggregate(const std::string &uid, const std::string &sub_device_uid) {
    const auto string = [](const std::string &value) {
      return CFStringCreateWithCString(nullptr, value.c_str(), kCFStringEncodingUTF8);
    };
    const auto dictionary = [] {
      return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    };
    const auto sub_uid = string(sub_device_uid);
    const auto aggregate_uid = string(uid);

    const auto sub_device = dictionary();
    CFDictionarySetValue(sub_device, CFSTR(kAudioSubDeviceUIDKey), sub_uid);
    const auto sub_devices = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    CFArrayAppendValue(sub_devices, sub_device);

    const auto description = dictionary();
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceUIDKey), aggregate_uid);
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceNameKey), CFSTR("Sunshine microphone test"));
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceIsPrivateKey), kCFBooleanTrue);
    CFDictionarySetValue(description, CFSTR(kAudioAggregateDeviceSubDeviceListKey), sub_devices);

    AudioObjectID device = kAudioObjectUnknown;
    AudioHardwareCreateAggregateDevice(description, &device);
    for (const auto object : std::initializer_list<CFTypeRef> {description, sub_devices, sub_device, sub_uid, aggregate_uid}) {
      CFRelease(object);
    }
    return device;
  }

  /**
   * @brief Samples recorded from the input of a loopback device.
   */
  struct recording_t {
    std::mutex mutex;
    std::vector<float> samples;
  };

  OSStatus record(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *input, const AudioTimeStamp *, AudioBufferList *, const AudioTimeStamp *, void *context) {
    auto *recording = static_cast<recording_t *>(context);
    if (input && input->mNumberBuffers) {
      const auto &buffer = input->mBuffers[0];
      const auto *data = static_cast<const float *>(buffer.mData);
      std::lock_guard lock {recording->mutex};
      for (std::size_t i = 0; i < buffer.mDataByteSize / sizeof(float); i += buffer.mNumberChannels) {
        recording->samples.push_back(data[i]);
      }
    }
    return noErr;
  }
}  // namespace

TEST(MacMicOutputTest, ListsDevicesWithUniqueIdentifiers) {
  auto devices = platf::mic_output_devices();
  std::ranges::sort(devices, {}, &platf::mic_output_device_t::uid);
  EXPECT_EQ(std::ranges::adjacent_find(devices, {}, &platf::mic_output_device_t::uid), devices.end());
  for (const auto &device : devices) {
    EXPECT_FALSE(device.uid.empty());
    EXPECT_TRUE(device.has_input || device.has_output) << device.name;
    EXPECT_NE(find_device(device.uid), kAudioObjectUnknown) << device.name;
  }
}

TEST(MacMicOutputTest, WaitsForAMissingDevice) {
  const auto output = platf::mic_output("a device that doesn't exist", "");
  ASSERT_TRUE(output);
  EXPECT_FALSE(output->maintain());
  EXPECT_FALSE(output->maintain());
  EXPECT_EQ(output->buffered(), 0U);
}

/**
 * @brief Plays silence into the installed loopback device, so it only runs on request.
 */
TEST(MacMicOutputTest, PlaysIntoADeviceThatDisappearsAndReturns) {
  if (!std::getenv("SUNSHINE_TEST_MIC_OUTPUT")) {
    GTEST_SKIP() << "Set SUNSHINE_TEST_MIC_OUTPUT to open the loopback device for output";
  }
  const auto loopback = client_mic::select_device(platf::mic_output_devices(), "", "").device;
  if (!loopback) {
    GTEST_SKIP() << "No loopback device is installed";
  }

  {
    const auto output = platf::mic_output("", "");
    ASSERT_TRUE(output->maintain());
    EXPECT_TRUE(consumes(*output));
    EXPECT_TRUE(output->maintain());
  }

  const auto uid = "dev.lizardbyte.sunshine.test-mic"s;
  auto aggregate = create_private_aggregate(uid, loopback->uid);
  ASSERT_NE(aggregate, kAudioObjectUnknown);
  std::this_thread::sleep_for(300ms);
  const auto output = platf::mic_output(uid, "");
  EXPECT_TRUE(output->maintain());
  EXPECT_TRUE(consumes(*output));

  AudioHardwareDestroyAggregateDevice(aggregate);
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(output->maintain());

  aggregate = create_private_aggregate(uid, loopback->uid);
  std::this_thread::sleep_for(300ms);
  EXPECT_TRUE(output->maintain());
  EXPECT_TRUE(consumes(*output));
  AudioHardwareDestroyAggregateDevice(aggregate);
}

/**
 * @brief Plays a short tone and records it. Recording can ask for microphone permission, so it only runs on request.
 */
TEST(MacMicOutputTest, ApplicationsRecordThePlayedTone) {
  if (!std::getenv("SUNSHINE_TEST_MIC_LOOPBACK")) {
    GTEST_SKIP() << "Set SUNSHINE_TEST_MIC_LOOPBACK to play a tone into the loopback device and record it";
  }
  const auto loopback = client_mic::select_device(platf::mic_output_devices(), "", "").device;
  if (!loopback) {
    GTEST_SKIP() << "No loopback device is installed";
  }

  const auto device = find_device(loopback->uid);
  const AudioObjectPropertyAddress address {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  Float64 rate = 0;
  UInt32 size = sizeof(rate);
  ASSERT_EQ(AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &rate), noErr);

  recording_t recording;
  AudioDeviceIOProcID proc = nullptr;
  ASSERT_EQ(AudioDeviceCreateIOProcID(device, record, &recording, &proc), noErr);
  ASSERT_EQ(AudioDeviceStart(device, proc), noErr);

  const auto output = platf::mic_output("", "");
  EXPECT_TRUE(output->maintain());
  std::vector<float> tone(4800);
  for (std::size_t i = 0; i < tone.size(); ++i) {
    tone[i] = static_cast<float>(0.1 * std::sin(2 * std::numbers::pi * 1000 * static_cast<double>(i) / client_mic::SAMPLE_RATE));
  }
  output->write(tone);
  std::this_thread::sleep_for(500ms);
  AudioDeviceStop(device, proc);
  AudioDeviceDestroyIOProcID(device, proc);

  std::lock_guard lock {recording.mutex};
  const auto first = std::ranges::find_if(recording.samples, [](float sample) {
    return std::abs(sample) > 0.02f;
  });
  const auto count = static_cast<std::ptrdiff_t>(rate * 0.05);
  ASSERT_GT(recording.samples.end() - first, count) << "nothing was recorded; check the microphone permission";
  double sine = 0;
  double cosine = 0;
  for (std::ptrdiff_t i = 0; i < count; ++i) {
    const auto angle = 2 * std::numbers::pi * 1000 * static_cast<double>(i) / rate;
    sine += first[i] * std::sin(angle);
    cosine += first[i] * std::cos(angle);
  }
  EXPECT_NEAR(2 * std::hypot(sine, cosine) / static_cast<double>(count), 0.1, 0.03);
}

#endif  // __APPLE__
