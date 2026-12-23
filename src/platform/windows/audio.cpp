/**
 * @file src/platform/windows/audio.cpp
 * @brief Definitions for Windows audio capture.
 */
#define INITGUID

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>
#include <opus/opus.h>

// platform includes
#include <Audioclient.h>
#include <endpointvolume.h>
#include <avrt.h>
// MAX_CLASS_NAME_LEN lives here rather than in setupapi.h, which is where the
// SetupDi* functions that need it are declared.
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <newdev.h>
#include <roapi.h>
#include <setupapi.h>
#include <synchapi.h>

// local includes
#include "audio_timing.h"
#include "capture_target.h"
#include "default_roles.h"
#include "mic_decoder.h"
#include "mic_reopen.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/state_storage.h"
#include "steam_audio.h"
#include "utf_utils.h"

// Must be the last included file
// clang-format off
#include "PolicyConfig.h"
// clang-format on

#ifdef DOXYGEN
/**
 * @brief Property key for a device description.
 */
extern const PROPERTYKEY PKEY_Device_DeviceDesc;
/**
 * @brief Property key for a device friendly name.
 */
extern const PROPERTYKEY PKEY_Device_FriendlyName;
/**
 * @brief Property key for a device interface friendly name.
 */
extern const PROPERTYKEY PKEY_DeviceInterface_FriendlyName;
#else
DEFINE_PROPERTYKEY(PKEY_Device_DeviceDesc, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 2);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_Device_FriendlyName, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 14);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_DeviceInterface_FriendlyName, 0x026e516e, 0xb814, 0x414b, 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22, 2);
#endif

#if defined(__x86_64) || defined(__x86_64__) || defined(__amd64) || defined(__amd64__) || defined(_M_AMD64)
  #define STEAM_DRIVER_SUBDIR L"x64"
#endif

namespace {

  constexpr auto SAMPLE_RATE = 48000;
#ifdef STEAM_DRIVER_SUBDIR
  // Where Steam keeps both streaming audio drivers. Caracal's own copies are
  // staged into the same folder when Steam's are missing, so there is one place
  // to read whichever installed them.
  constexpr auto STEAM_AUDIO_DRIVER_DIR = L"%CommonProgramFiles(x86)%\\Steam\\drivers\\Windows10\\" STEAM_DRIVER_SUBDIR;

  // Caracal's copies, beside the host binary like the ViGEmBus installer.
  constexpr auto CARACAL_AUDIO_DRIVER_DIR = "steam-audio-drivers";

  // The MEDIA class, taken from the two .inf files: Class=MEDIA,
  // ClassGUID={4d36e96c-e325-11ce-bfc1-08002be10318}. Written out rather than
  // taken from devguid.h, which would need INITGUID and would then define every
  // device class GUID in this translation unit.
  constexpr GUID STEAM_AUDIO_CLASS_GUID = {0x4d36e96c, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

  /**
   * @brief Everything that differs between the speakers and the microphone.
   */
  struct steam_audio_driver_t {
    const wchar_t *inf;  ///< Driver information file; its presence is what status() reads.
    const wchar_t *sys;  ///< Kernel driver the .inf copies into system32\drivers.
    const wchar_t *cat;  ///< Signature catalog the .inf names in CatalogFile.
    const wchar_t *hardware_id;  ///< Root-enumerated hardware id from the .inf's Models section.
    const char *display_name;  ///< What the device calls itself, for messages and the log.
  };

  constexpr steam_audio_driver_t STEAM_SPEAKERS_DRIVER {
    L"SteamStreamingSpeakers.inf",
    L"SteamStreamingSpeakers.sys",
    L"SteamStreamingSpeakers.cat",
    L"ROOT\\SteamStreamingSpeakers",
    "Steam Streaming Speakers",
  };

  constexpr steam_audio_driver_t STEAM_MICROPHONE_DRIVER {
    L"SteamStreamingMicrophone.inf",
    L"SteamStreamingMicrophone.sys",
    L"SteamStreamingMicrophone.cat",
    L"ROOT\\SteamStreamingMicrophone",
    "Steam Streaming Microphone",
  };

  /**
   * @brief How many device nodes carry this hardware id.
   *
   * @param hardware_id Root-enumerated id to look for.
   * @param present_only Count only devices Windows reports as present, rather
   *                     than every node the registry knows about.
   * @return Number of matching MEDIA device nodes.
   */
  int steam_audio_device_count(const wchar_t *hardware_id, bool present_only) {
    auto dev_info = SetupDiGetClassDevsW(&STEAM_AUDIO_CLASS_GUID, nullptr, nullptr, present_only ? DIGCF_PRESENT : 0);
    if (dev_info == INVALID_HANDLE_VALUE) {
      return 0;
    }
    auto fg = util::fail_guard([dev_info]() {
      SetupDiDestroyDeviceInfoList(dev_info);
    });

    int found = 0;
    SP_DEVINFO_DATA data {};
    data.cbSize = sizeof(data);
    for (DWORD index = 0; SetupDiEnumDeviceInfo(dev_info, index, &data); ++index) {
      DWORD required = 0;
      SetupDiGetDeviceRegistryPropertyW(dev_info, &data, SPDRP_HARDWAREID, nullptr, nullptr, 0, &required);
      if (required < sizeof(wchar_t)) {
        continue;
      }

      std::vector<BYTE> buffer(required + sizeof(wchar_t), 0);
      if (!SetupDiGetDeviceRegistryPropertyW(dev_info, &data, SPDRP_HARDWAREID, nullptr, buffer.data(), required, nullptr)) {
        continue;
      }

      // SPDRP_HARDWAREID is REG_MULTI_SZ: ids back to back, ended by an empty
      // one. Matching is case-insensitive because the registry's spelling of
      // the id is whatever the installer that wrote it used.
      for (auto id = (const wchar_t *) buffer.data(); *id; id += std::wcslen(id) + 1) {
        if (CompareStringOrdinal(id, -1, hardware_id, -1, TRUE) == CSTR_EQUAL) {
          ++found;
          break;
        }
      }
    }

    return found;
  }

  /**
   * @brief Create the root-enumerated device one of the drivers binds to.
   *
   * @param driver Which driver's device to create.
   * @param error_message Set to a plain-English reason on failure.
   * @return `true` when the device node exists afterwards.
   */
  bool create_steam_audio_device(const steam_audio_driver_t &driver, std::string &error_message) {
    auto dev_info = SetupDiCreateDeviceInfoList(&STEAM_AUDIO_CLASS_GUID, nullptr);
    if (dev_info == INVALID_HANDLE_VALUE) {
      error_message = std::format("Windows would not start a device install for the {} (error {})", driver.display_name, GetLastError());
      return false;
    }
    auto fg = util::fail_guard([dev_info]() {
      SetupDiDestroyDeviceInfoList(dev_info);
    });

    WCHAR class_name[MAX_CLASS_NAME_LEN] = {};
    if (!SetupDiClassNameFromGuidW(&STEAM_AUDIO_CLASS_GUID, class_name, ARRAYSIZE(class_name), nullptr)) {
      error_message = std::format("Windows does not recognize the MEDIA device class (error {})", GetLastError());
      return false;
    }

    SP_DEVINFO_DATA data {};
    data.cbSize = sizeof(data);
    if (!SetupDiCreateDeviceInfoW(dev_info, class_name, &STEAM_AUDIO_CLASS_GUID, nullptr, nullptr, DICD_GENERATE_ID, &data)) {
      error_message = std::format("Creating the {} device failed (error {})", driver.display_name, GetLastError());
      return false;
    }

    // One id, then the empty string that ends a REG_MULTI_SZ.
    std::wstring hardware_id {driver.hardware_id};
    std::vector<wchar_t> multi_sz(hardware_id.begin(), hardware_id.end());
    multi_sz.push_back(L'\0');
    multi_sz.push_back(L'\0');
    if (!SetupDiSetDeviceRegistryPropertyW(dev_info, &data, SPDRP_HARDWAREID, (const BYTE *) multi_sz.data(), (DWORD) (multi_sz.size() * sizeof(wchar_t)))) {
      error_message = std::format("Naming the new {} device failed (error {})", driver.display_name, GetLastError());
      return false;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, dev_info, &data)) {
      error_message = std::format("Registering the new {} device failed (error {})", driver.display_name, GetLastError());
      return false;
    }

    BOOST_LOG(info) << "Created the " << driver.display_name << " device";
    return true;
  }

  /**
   * @brief Turn a driver-install error code into a sentence worth reading.
   *
   * @param driver Driver that failed to install.
   * @param err Value from GetLastError() straight after the failing call.
   * @return Reason, naming the device.
   */
  std::string describe_driver_install_error(const steam_audio_driver_t &driver, DWORD err) {
    switch (err) {
      case ERROR_ACCESS_DENIED:
        return std::format("Installing the {} driver needs administrator rights", driver.display_name);
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        return std::format("Windows could not read the {} driver files", driver.display_name);
      case ERROR_NO_MORE_ITEMS:
        return std::format("Windows found no device for the {} driver to install onto", driver.display_name);
      default:
        break;
    }

    // Half the codes that come back here have no message text in Windows at
    // all, so the number on its own tells nobody anything. Point at the log
    // that does have the reason in it.
    return std::format(
      "Installing the {} driver failed with Windows error {} (0x{:08x}). C:\\Windows\\INF\\setupapi.dev.log records why.",
      driver.display_name,
      err,
      err
    );
  }
#endif

  constexpr auto waveformat_mask_stereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

  constexpr auto waveformat_mask_surround51_with_backspeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;

  constexpr auto waveformat_mask_surround51_with_sidespeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  constexpr auto waveformat_mask_surround71 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                              SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                              SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT |
                                              SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  enum class sample_format_e {
    f32,
    s32,
    s24in32,
    s24,
    s16,
    _size,
  };

  constexpr WAVEFORMATEXTENSIBLE create_waveformat(sample_format_e sample_format, WORD channel_count, DWORD channel_mask) {
    WAVEFORMATEXTENSIBLE waveformat = {};

    switch (sample_format) {
      default:
      case sample_format_e::f32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s24in32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s24:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 24;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s16:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 16;
        waveformat.Samples.wValidBitsPerSample = 16;
        break;
    }

    static_assert((int) sample_format_e::_size == 5, "Unrecognized sample_format_e");

    waveformat.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    waveformat.Format.nChannels = channel_count;
    waveformat.Format.nSamplesPerSec = SAMPLE_RATE;

    waveformat.Format.nBlockAlign = waveformat.Format.nChannels * waveformat.Format.wBitsPerSample / 8;
    waveformat.Format.nAvgBytesPerSec = waveformat.Format.nSamplesPerSec * waveformat.Format.nBlockAlign;
    waveformat.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    waveformat.dwChannelMask = channel_mask;

    return waveformat;
  }

  using virtual_sink_waveformats_t = std::vector<WAVEFORMATEXTENSIBLE>;

  /**
   * @brief List of supported waveformats for an N-channel virtual audio device
   * @tparam channel_count Number of virtual audio channels
   * @returns std::vector<WAVEFORMATEXTENSIBLE>
   * @note The list of virtual formats returned are sorted in preference order and the first valid
   *       format will be used. All bits-per-sample options are listed because we try to match
   *       this to the default audio device. See also: set_format() below.
   */
  template<WORD channel_count>
  virtual_sink_waveformats_t create_virtual_sink_waveformats() {
    if constexpr (channel_count == 2) {
      auto channel_mask = waveformat_mask_stereo;
      // The 32-bit formats are a lower priority for stereo because using one will disable Dolby/DTS
      // spatial audio mode if the user enabled it on the Steam speaker.
      return {
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
      };
    } else if (channel_count == 6) {
      auto channel_mask1 = waveformat_mask_surround51_with_backspeakers;
      auto channel_mask2 = waveformat_mask_surround51_with_sidespeakers;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask2),
      };
    } else if (channel_count == 8) {
      auto channel_mask = waveformat_mask_surround71;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
      };
    }
  }

  std::string waveformat_to_pretty_string(const WAVEFORMATEXTENSIBLE &waveformat) {
    std::string result = waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT ? "F" :
                         waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_PCM        ? "S" :
                                                                                   "UNKNOWN";

    result += std::format("{} {} ", static_cast<int>(waveformat.Samples.wValidBitsPerSample), static_cast<int>(waveformat.Format.nSamplesPerSec));

    switch (waveformat.dwChannelMask) {
      case waveformat_mask_stereo:
        result += "2.0";
        break;

      case waveformat_mask_surround51_with_backspeakers:
        result += "5.1";
        break;

      case waveformat_mask_surround51_with_sidespeakers:
        result += "5.1 (sidespeakers)";
        break;

      case waveformat_mask_surround71:
        result += "7.1";
        break;

      default:
        result += std::format("{} channels (unrecognized)", static_cast<int>(waveformat.Format.nChannels));
        break;
    }

    return result;
  }

}  // namespace

using namespace std::literals;

namespace platf::audio {
  /**
   * @brief Release the COM or platform reference owned by the pointer.
   *
   * @param p Pointer passed to the deleter or conversion helper.
   */
  template<class T>
  void Release(T *p) {
    p->Release();
  }

  /**
   * @brief Free memory allocated by COM task APIs.
   *
   * @param p Pointer passed to the deleter or conversion helper.
   */
  template<class T>
  void co_task_free(T *p) {
    CoTaskMemFree((LPVOID) p);
  }

  /**
   * @brief COM device enumerator pointer for WASAPI endpoint discovery.
   */
  using device_enum_t = util::safe_ptr<IMMDeviceEnumerator, Release<IMMDeviceEnumerator>>;
  /**
   * @brief COM pointer to a Windows audio endpoint device.
   */
  using device_t = util::safe_ptr<IMMDevice, Release<IMMDevice>>;
  /**
   * @brief COM pointer to a collection of Windows audio endpoint devices.
   */
  using collection_t = util::safe_ptr<IMMDeviceCollection, Release<IMMDeviceCollection>>;
  /**
   * @brief COM pointer to the WASAPI audio client interface.
   */
  using audio_client_t = util::safe_ptr<IAudioClient, Release<IAudioClient>>;
  /**
   * @brief COM pointer to the WASAPI capture client interface.
   */
  using audio_capture_t = util::safe_ptr<IAudioCaptureClient, Release<IAudioCaptureClient>>;
  /**
   * @brief COM pointer to the WASAPI render client interface.
   *
   * The only thing in Caracal that writes audio into a Windows endpoint rather
   * than reading it out: client microphone audio played into the Steam
   * Streaming Microphone's render side.
   */
  using audio_render_t = util::safe_ptr<IAudioRenderClient, Release<IAudioRenderClient>>;
  /**
   * @brief COM pointer to an endpoint's volume control.
   */
  using volume_t = util::safe_ptr<IAudioEndpointVolume, Release<IAudioEndpointVolume>>;
  /**
   * @brief CoTaskMem-allocated WAVEFORMATEX pointer.
   */
  using wave_format_t = util::safe_ptr<WAVEFORMATEX, co_task_free<WAVEFORMATEX>>;
  /**
   * @brief CoTaskMem-allocated wide string pointer.
   */
  using wstring_t = util::safe_ptr<WCHAR, co_task_free<WCHAR>>;
  /**
   * @brief Windows HANDLE wrapper closed with `CloseHandle`.
   */
  using handle_t = util::safe_ptr_v2<void, BOOL, CloseHandle>;
  /**
   * @brief COM pointer to the Windows policy configuration interface.
   */
  using policy_t = util::safe_ptr<IPolicyConfig, Release<IPolicyConfig>>;
  /**
   * @brief COM pointer to a Windows property store.
   */
  using prop_t = util::safe_ptr<IPropertyStore, Release<IPropertyStore>>;

  /**
   * @brief Initializes COM for the current thread and uninitializes it on exit.
   */
  class co_init_t: public deinit_t {
  public:
    co_init_t() {
      // S_OK and S_FALSE both take a reference that the destructor has to give back.
      // RPC_E_CHANGED_MODE means the thread already runs COM in another apartment model,
      // an STA started by something else: COM works as it is, nothing was added here, and
      // calling CoUninitialize for it would drop the owner's reference instead.
      initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_SPEED_OVER_MEMORY));
    }

    ~co_init_t() override {
      if (initialized) {
        CoUninitialize();
      }
    }

  private:
    bool initialized = false;
  };

  /**
   * @brief RAII wrapper that initializes and clears a Windows PROPVARIANT.
   */
  class prop_var_t {
  public:
    prop_var_t() {
      PropVariantInit(&prop);
    }

    ~prop_var_t() {
      PropVariantClear(&prop);
    }

    PROPVARIANT prop;  ///< Variant value returned by Windows property-store queries.
  };

  /**
   * @brief Windows audio format details selected for capture.
   */
  struct format_t {
    WORD channel_count;  ///< Channel count.
    std::string name;  ///< Human-readable name for this item.
    int capture_waveformat_channel_mask;  ///< Capture waveformat channel mask.
    virtual_sink_waveformats_t virtual_sink_waveformats;  ///< Virtual sink waveformats.
  };

  /**
   * @brief Formats.
   */
  const std::array<const format_t, 3> formats = {
    format_t {
      2,
      "Stereo",
      waveformat_mask_stereo,
      create_virtual_sink_waveformats<2>(),
    },
    format_t {
      6,
      "Surround 5.1",
      waveformat_mask_surround51_with_backspeakers,
      create_virtual_sink_waveformats<6>(),
    },
    format_t {
      8,
      "Surround 7.1",
      waveformat_mask_surround71,
      create_virtual_sink_waveformats<8>(),
    },
  };

  /**
   * @brief Create audio client.
   *
   * @param device D3D, audio, or platform device used by the operation.
   * @param format Pixel, audio, or protocol format being converted.
   * @return Constructed audio client object.
   */
  audio_client_t make_audio_client(device_t &device, const format_t &format) {
    audio_client_t audio_client;
    auto status = device->Activate(
      IID_IAudioClient,
      CLSCTX_ALL,
      nullptr,
      (void **) &audio_client
    );

    if (FAILED(status)) {
      BOOST_LOG(error) << "Couldn't activate Device: [0x"sv << util::hex(status).to_string_view() << ']';

      return nullptr;
    }

    WAVEFORMATEXTENSIBLE capture_waveformat =
      create_waveformat(sample_format_e::f32, format.channel_count, format.capture_waveformat_channel_mask);

    {
      wave_format_t mixer_waveformat;
      status = audio_client->GetMixFormat(&mixer_waveformat);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't get mix format for audio device: [0x"sv << util::hex(status).to_string_view() << ']';
        return nullptr;
      }

      // Prefer the native channel layout of captured audio device when channel counts match
      if (mixer_waveformat->nChannels == format.channel_count &&
          mixer_waveformat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
          mixer_waveformat->cbSize >= 22) {
        auto waveformatext_pointer = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mixer_waveformat.get());
        capture_waveformat.dwChannelMask = waveformatext_pointer->dwChannelMask;
      }

      BOOST_LOG(info) << "Audio mixer format is "sv << mixer_waveformat->wBitsPerSample << "-bit, "sv
                      << mixer_waveformat->nSamplesPerSec << " Hz, "sv
                      << ((mixer_waveformat->nSamplesPerSec != 48000) ? "will be resampled to 48000 by Windows"sv : "no resampling needed"sv);
    }

    status = audio_client->Initialize(
      AUDCLNT_SHAREMODE_SHARED,
      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,  // Enable automatic resampling to 48 KHz
      0,
      0,
      (LPWAVEFORMATEX) &capture_waveformat,
      nullptr
    );

    if (status) {
      BOOST_LOG(error) << "Couldn't initialize audio client for ["sv << format.name << "]: [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    BOOST_LOG(info) << "Audio capture format is "sv << logging::bracket(waveformat_to_pretty_string(capture_waveformat));

    return audio_client;
  }

  /**
   * @brief Query the default Windows render endpoint.
   *
   * @param device_enum Windows multimedia device enumerator.
   * @return Default render endpoint, or an empty handle if lookup fails.
   */
  device_t default_device(device_enum_t &device_enum) {
    device_t device;
    HRESULT status;
    status = device_enum->GetDefaultAudioEndpoint(
      eRender,
      eConsole,
      &device
    );

    if (FAILED(status)) {
      BOOST_LOG(error) << "Couldn't get default audio endpoint [0x"sv << util::hex(status).to_string_view() << ']';

      return nullptr;
    }

    return device;
  }

  /**
   * @brief Open an endpoint by its ID.
   *
   * @param device_enum Windows multimedia device enumerator.
   * @param id Endpoint ID.
   * @return The endpoint, or an empty handle when it isn't active.
   */
  device_t active_device(device_enum_t &device_enum, const std::wstring &id) {
    device_t device;
    DWORD state = 0;
    if (FAILED(device_enum->GetDevice(id.c_str(), &device)) || !device ||
        FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
      return nullptr;
    }

    return device;
  }

  /**
   * @brief Windows audio endpoint notification callback registered with MMDevice.
   */
  class audio_notification_t: public ::IMMNotificationClient {
  public:
    audio_notification_t() {
    }

    // IUnknown implementation (unused by IMMDeviceEnumerator)
    /**
     * @brief Satisfy IUnknown reference counting for the notification callback.
     *
     * @return Static reference count because the callback lifetime is externally owned.
     */
    ULONG STDMETHODCALLTYPE AddRef() {
      return 1;
    }

    /**
     * @brief Release the COM or platform reference owned by the pointer.
     *
     * @return Reference count or status returned after releasing the object.
     */
    ULONG STDMETHODCALLTYPE Release() {
      return 1;
    }

    /**
     * @brief Return the supported COM interface for the notification callback.
     *
     * @param riid COM interface identifier requested by QueryInterface.
     * @param ppvInterface Output pointer receiving the requested interface.
     * @return S_OK when the interface is supported; E_NOINTERFACE otherwise.
     */
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID **ppvInterface) {
      if (IID_IUnknown == riid) {
        AddRef();
        *ppvInterface = (IUnknown *) this;
        return S_OK;
      } else if (__uuidof(IMMNotificationClient) == riid) {
        AddRef();
        *ppvInterface = (IMMNotificationClient *) this;
        return S_OK;
      } else {
        *ppvInterface = nullptr;
        return E_NOINTERFACE;
      }
    }

    // IMMNotificationClient
    /**
     * @brief Handle a Windows default-audio-device change notification.
     *
     * @param flow Audio endpoint data-flow direction.
     * @param role Audio endpoint role used for default-device lookup.
     * @param pwstrDeviceId Windows endpoint ID for the new default device.
     * @return S_OK after recording the render-device change notification.
     */
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDeviceId) {
      if (flow == eRender) {
        default_render_device_changed_flag.store(true);
      }
      return S_OK;
    }

    /**
     * @brief Handle a new endpoint.
     *
     * @param pwstrDeviceId Windows endpoint ID for the added device.
     * @return S_OK after recording that a device arrived.
     */
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) {
      device_arrived_flag.store(true);
      return S_OK;
    }

    /**
     * @brief Ignore endpoint-removal notifications.
     *
     * @param pwstrDeviceId Windows endpoint ID for the removed device.
     * @return S_OK because Sunshine does not act on this notification.
     */
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    /**
     * @brief Handle Windows audio endpoint state changes.
     *
     * @param pwstrDeviceId Audio device ID.
     * @param dwNewState New device state.
     * @return COM status code.
     */
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(
      LPCWSTR pwstrDeviceId,
      DWORD dwNewState
    ) {
      if (dwNewState == DEVICE_STATE_ACTIVE) {
        device_arrived_flag.store(true);
      }
      return S_OK;
    }

    /**
     * @brief Handle Windows audio endpoint property changes.
     *
     * @param pwstrDeviceId Audio device ID.
     * @param key Changed property key.
     * @return COM status code.
     */
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
      LPCWSTR pwstrDeviceId,
      const PROPERTYKEY key
    ) {
      return S_OK;
    }

    /**
     * @brief Checks if the default rendering device changed and resets the change flag
     * @return `true` if the device changed since last call
     */
    bool check_default_render_device_changed() {
      return default_render_device_changed_flag.exchange(false);
    }

    /**
     * @brief Checks if a device became available and resets the arrival flag
     * @return `true` if a device arrived since last call
     */
    bool check_device_arrived() {
      return device_arrived_flag.exchange(false);
    }

  private:
    std::atomic_bool default_render_device_changed_flag;
    std::atomic_bool device_arrived_flag {true};  ///< Set at first, for a device that came just before this was registered.
  };

  /**
   * @brief WASAPI microphone capture stream and endpoint notification state.
   */
  class mic_wasapi_t: public mic_t {
  public:
    /**
     * @brief Deliver a captured audio sample to Sunshine's audio pipeline.
     *
     * @param sample_out Sample out.
     * @return Capture status reported to the streaming pipeline.
     */
    capture_e sample(std::vector<float> &sample_out) override {
      auto sample_size = sample_out.size();

      // Refill the sample buffer if needed
      while (sample_buf_pos - std::begin(sample_buf) < sample_size) {
        auto capture_result = _fill_buffer();
        if (capture_result == capture_e::timeout && silence_clock) {
          // Write the silence that is due, which is none while audio is only late
          const auto room = (std::uint32_t) ((std::end(sample_buf) - sample_buf_pos) / channels);
          const auto silence = (std::size_t) silence_clock->take(queue_read_at, room) * channels;
          std::fill_n(sample_buf_pos, silence, 0.0f);
          sample_buf_pos += silence;
        } else if (capture_result != capture_e::ok) {
          return capture_result;
        }
      }

      // Fill the output buffer with samples
      std::copy_n(std::begin(sample_buf), sample_size, std::begin(sample_out));

      // Move any excess samples to the front of the buffer
      std::move(&sample_buf[sample_size], sample_buf_pos, std::begin(sample_buf));
      sample_buf_pos -= sample_size;

      return capture_e::ok;
    }

    /**
     * @brief Initialize WASAPI capture for the selected audio endpoint.
     *
     * @param sample_rate Audio sample rate in hertz.
     * @param frame_size Number of samples captured per audio frame.
     * @param channels_out Channels out.
     * @param continuous Whether silent audio should continue to be emitted.
     * @param target Endpoint to capture.
     * @return 0 on success; nonzero or negative platform status on failure.
     */
    int init(std::uint32_t sample_rate, std::uint32_t frame_size, std::uint32_t channels_out, bool continuous, const capture_target_t &target) {
      audio_event.reset(CreateEventA(nullptr, FALSE, FALSE, nullptr));
      if (!audio_event) {
        BOOST_LOG(error) << "Couldn't create Event handle"sv;

        return -1;
      }

      HRESULT status;

      status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = device_enum->RegisterEndpointNotificationCallback(&endpt_notification);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't register endpoint notification [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      follows_default = target.follows_default();
      auto device = follows_default ? default_device(device_enum) : active_device(device_enum, target.device_id);
      if (!device) {
        return -1;
      }

      for (const auto &format : formats) {
        if (format.channel_count != channels_out) {
          BOOST_LOG(debug) << "Skipping audio format ["sv << format.name << "] with channel count ["sv
                           << format.channel_count << " != "sv << channels_out << ']';
          continue;
        }

        BOOST_LOG(debug) << "Trying audio format ["sv << format.name << ']';
        audio_client = make_audio_client(device, format);

        if (audio_client) {
          BOOST_LOG(debug) << "Found audio format ["sv << format.name << ']';
          channels = channels_out;
          break;
        }
      }

      if (!audio_client) {
        BOOST_LOG(error) << "Couldn't find supported format for audio"sv;
        return -1;
      }

      // A failed call left this uninitialized, and a zero wait would spin the capture thread.
      REFERENCE_TIME default_latency = 100000;  // 10 ms, the usual shared-mode period
      if (FAILED(audio_client->GetDevicePeriod(&default_latency, nullptr)) || default_latency <= 0) {
        default_latency = 100000;
      }
      default_latency_ms = device_period_ms(default_latency);

      std::uint32_t frames;
      status = audio_client->GetBufferSize(&frames);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't acquire the number of audio frames [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      if (continuous) {
        silence_clock.emplace(sample_rate, default_latency, frames, std::chrono::steady_clock::now());
      }

      // *2 --> needs to fit double
      sample_buf = util::buffer_t<float> {std::max(frames, frame_size) * 2 * channels_out};
      sample_buf_pos = std::begin(sample_buf);

      status = audio_client->GetService(IID_IAudioCaptureClient, (void **) &audio_capture);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't initialize audio capture client [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = audio_client->SetEventHandle(audio_event.get());
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't set event handle [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      {
        DWORD task_index = 0;
        mmcss_task_handle = AvSetMmThreadCharacteristics("Pro Audio", &task_index);
        if (!mmcss_task_handle) {
          BOOST_LOG(error) << "Couldn't associate audio capture thread with Pro Audio MMCSS task [0x" << util::hex(GetLastError()).to_string_view() << ']';
        }
      }

      status = audio_client->Start();
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't start recording [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      return 0;
    }

    ~mic_wasapi_t() override {
      if (device_enum) {
        device_enum->UnregisterEndpointNotificationCallback(&endpt_notification);
      }

      if (audio_client) {
        audio_client->Stop();
      }

      if (mmcss_task_handle) {
        AvRevertMmThreadCharacteristics(mmcss_task_handle);
      }
    }

  private:
    capture_e _fill_buffer() {
      HRESULT status;

      // Total number of samples
      struct sample_aligned_t {
        std::uint32_t uninitialized;
        float *samples;
      } sample_aligned;

      // number of samples / number of channels
      struct block_aligned_t {
        std::uint32_t audio_sample_size;
      } block_aligned;

      // Check if the default audio device has changed
      if (endpt_notification.check_default_render_device_changed()) {
        // Invoke the audio_control_t's callback if it wants one
        if (default_endpt_changed_cb) {
          (*default_endpt_changed_cb)();
        }

        // Reinitialize to pick up the new default device. A chosen endpoint is captured
        // wherever the default goes.
        if (follows_default) {
          return capture_e::reinit;
        }
      }

      // Check if the chosen endpoint is back, while the default device stands in for it
      if (chosen_endpt_back_cb && endpt_notification.check_device_arrived() && (*chosen_endpt_back_cb)()) {
        return capture_e::reinit;
      }

      status = WaitForSingleObjectEx(audio_event.get(), default_latency_ms, FALSE);
      switch (status) {
        case WAIT_OBJECT_0:
        case WAIT_TIMEOUT:
          // A late event doesn't mean an empty queue, so look for packets either way.
          break;
        default:
          BOOST_LOG(error) << "Couldn't wait for audio event: [0x"sv << util::hex(status).to_string_view() << ']';
          return capture_e::error;
      }

      // Read before the queue is. See silence_clock_t.
      queue_read_at = std::chrono::steady_clock::now();

      bool captured = false;
      std::uint32_t packet_size {};
      for (
        status = audio_capture->GetNextPacketSize(&packet_size);
        SUCCEEDED(status) && packet_size > 0;
        status = audio_capture->GetNextPacketSize(&packet_size)
      ) {
        DWORD buffer_flags;
        status = audio_capture->GetBuffer(
          (BYTE **) &sample_aligned.samples,
          &block_aligned.audio_sample_size,
          &buffer_flags,
          nullptr,
          nullptr
        );

        switch (status) {
          case S_OK:
            break;
          // The device went away or changed format, the Windows audio service was
          // restarted, or the engine took the client's resources back. In each the client
          // is dead and the next one may work, which is what reinit is for; reporting an
          // error here ended audio for the rest of the stream.
          case AUDCLNT_E_DEVICE_INVALIDATED:
          case AUDCLNT_E_SERVICE_NOT_RUNNING:
          case AUDCLNT_E_RESOURCES_INVALIDATED:
            return capture_e::reinit;
          default:
            BOOST_LOG(error) << "Couldn't capture audio [0x"sv << util::hex(status).to_string_view() << ']';
            return capture_e::error;
        }

        if (buffer_flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
          BOOST_LOG(debug) << "Audio capture signaled buffer discontinuity";
        }

        sample_aligned.uninitialized = std::end(sample_buf) - sample_buf_pos;
        auto n = std::min(sample_aligned.uninitialized, block_aligned.audio_sample_size * channels);

        if (n < block_aligned.audio_sample_size * channels) {
          BOOST_LOG(warning) << "Audio capture buffer overflow";
        }

        if (buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT) {
          std::fill_n(sample_buf_pos, n, 0);
        } else {
          std::copy_n(sample_aligned.samples, n, sample_buf_pos);
        }

        sample_buf_pos += n;
        captured = true;

        audio_capture->ReleaseBuffer(block_aligned.audio_sample_size);
      }

      if (status == AUDCLNT_E_DEVICE_INVALIDATED || status == AUDCLNT_E_SERVICE_NOT_RUNNING || status == AUDCLNT_E_RESOURCES_INVALIDATED) {
        return capture_e::reinit;
      }

      if (FAILED(status)) {
        return capture_e::error;
      }

      if (!captured) {
        return capture_e::timeout;
      }
      if (silence_clock) {
        silence_clock->captured(queue_read_at);
      }
      return capture_e::ok;
    }

  public:
    handle_t audio_event;  ///< Event signaled by WASAPI when captured audio is available.

    device_enum_t device_enum;  ///< Device enum.
    device_t device;  ///< WASAPI endpoint device selected for capture.
    audio_client_t audio_client;  ///< WASAPI audio client configured for shared-mode capture.
    audio_capture_t audio_capture;  ///< WASAPI capture client used to read sample packets.

    audio_notification_t endpt_notification;  ///< Endpoint notification callback registered with Windows.
    std::optional<std::function<void()>> default_endpt_changed_cb;  ///< Callback invoked when the default endpoint changes.
    std::optional<std::function<bool()>> chosen_endpt_back_cb;  ///< Asks whether the chosen endpoint is available again.
    bool follows_default = true;  ///< Whether the default endpoint is captured, whichever it is.

    DWORD default_latency_ms;  ///< WASAPI default device period, the longest wait for a packet.

    util::buffer_t<float> sample_buf;  ///< Floating-point sample buffer filled from WASAPI packets.
    float *sample_buf_pos;  ///< Current write position in `sample_buf`.
    int channels;  ///< Number of channels in the capture format.
    std::optional<silence_clock_t> silence_clock;  ///< Set when audio packets continue during silence.
    silence_clock_t::time_point queue_read_at;  ///< When `_fill_buffer` last looked for packets.

    HANDLE mmcss_task_handle = nullptr;  ///< MMCSS task handle for the audio capture thread.
  };

  static_assert(role_count == ERole_enum_count);

  /**
   * @brief Windows' default devices of one direction, read and set through COM.
   */
  class endpoint_roles_t: public default_roles_t {
  public:
    /**
     * @brief Use an audio control's interfaces, which have to outlive this object.
     *
     * @param policy Policy interface that sets default devices.
     * @param device_enum Enumerator that reads them.
     * @param flow Direction: eRender for playback, eCapture for recording.
     */
    endpoint_roles_t(policy_t &policy, device_enum_t &device_enum, EDataFlow flow):
        policy {policy},
        device_enum {device_enum},
        flow {flow} {
    }

    std::wstring current(std::size_t role) override {
      device_t device;
      if (FAILED(device_enum->GetDefaultAudioEndpoint(flow, (ERole) role, &device)) || !device) {
        return {};
      }

      wstring_t id;
      if (FAILED(device->GetId(&id)) || !id) {
        return {};
      }
      return id.get();
    }

    bool assign(std::size_t role, const std::wstring &id) override {
      // Copied for the same reason set_format() copies: the interface is undocumented.
      auto id_copy = id;
      auto status = policy->SetDefaultEndpoint(id_copy.c_str(), (ERole) role);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Couldn't make ["sv << utf_utils::to_utf8(id) << "] the default device for role ["sv << role << "]: 0x"sv << util::hex(status).to_string_view();
        return false;
      }
      return true;
    }

    bool available(const std::wstring &id) override {
      return (bool) active_device(device_enum, id);
    }

  private:
    policy_t &policy;
    device_enum_t &device_enum;
    EDataFlow flow;
  };

  /**
   * @brief Hides the Steam Streaming Speakers through COM, with the record in the state file.
   */
  class endpoint_visibility_t: public device_visibility_t {
  public:
    /**
     * @brief Use an audio control's interfaces, which have to outlive this object.
     *
     * @param policy Policy interface that hides and shows devices.
     * @param device_enum Enumerator that reads their state.
     * @param id Endpoint ID of the speakers, or empty when there is no record.
     */
    endpoint_visibility_t(policy_t &policy, device_enum_t &device_enum, std::wstring id):
        policy {policy},
        device_enum {device_enum},
        id {std::move(id)} {
    }

    std::optional<bool> visible() override {
      device_t device;
      DWORD state = 0;
      if (id.empty() || FAILED(device_enum->GetDevice(id.c_str(), &device)) || !device || FAILED(device->GetState(&state))) {
        return std::nullopt;
      }
      switch (state) {
        case DEVICE_STATE_ACTIVE:
          return true;
        case DEVICE_STATE_DISABLED:
          return false;
        default:
          return std::nullopt;  // Its driver or its hardware is gone.
      }
    }

    bool set_visible(bool visible) override {
      const auto status = policy->SetEndpointVisibility(id.c_str(), visible ? TRUE : FALSE);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Couldn't "sv << (visible ? "enable"sv : "disable"sv) << " the Steam Streaming Speakers: 0x"sv << util::hex(status).to_string_view();
        return false;
      }
      return true;
    }

    bool record() override {
      if (!statefile::save_hidden_speakers(utf_utils::to_utf8(id))) {
        BOOST_LOG(warning) << "Couldn't save that the Steam Streaming Speakers are about to be disabled, so they stay the default device"sv;
        return false;
      }
      return true;
    }

    void clear() override {
      statefile::clear_hidden_speakers();
    }

    void wait() override {
      std::this_thread::sleep_for(250ms);
    }

  private:
    policy_t &policy;
    device_enum_t &device_enum;
    std::wstring id;
  };

  /**
   * @brief Platform audio controller that manages sinks and microphone capture.
   */
  class audio_control_t: public ::platf::audio_control_t {
  public:
    /**
     * @brief Query host and virtual sink names available to Sunshine.
     *
     * @return Host and virtual sink names when the backend can report them.
     */
    std::optional<sink_t> sink_info() override {
      sink_t sink;

      // Fill host sink name with the device_id of the current default audio device.
      {
        auto device = default_device(device_enum);
        if (!device) {
          return std::nullopt;
        }

        audio::wstring_t id;
        if (FAILED(device->GetId(&id)) || !id) {
          return std::nullopt;
        }

        sink.host = utf_utils::to_utf8(id.get());
      }

      // Prepare to search for the device_id of the virtual audio sink device,
      // this device can be either user-configured or
      // the Steam Streaming Speakers we use by default.
      match_fields_list_t match_list;
      if (config::audio.virtual_sink.empty()) {
        match_list = match_steam_speakers();
      } else {
        match_list = match_all_fields(utf_utils::from_utf8(config::audio.virtual_sink));
      }

      // Search for the virtual audio sink device currently present in the system.
      auto matched = find_device_id(match_list);
      if (matched) {
        // Prepare to fill virtual audio sink names with device_id.
        auto device_id = utf_utils::to_utf8(matched->second);
        // Also prepend format name (basically channel layout at the moment)
        // because we don't want to extend the platform interface.
        sink.null = std::make_optional(sink_t::null_t {
          "virtual-"s + formats[0].name + device_id,
          "virtual-"s + formats[1].name + device_id,
          "virtual-"s + formats[2].name + device_id,
        });
      } else if (!config::audio.virtual_sink.empty()) {
        BOOST_LOG(warning) << "Couldn't find the specified virtual audio sink " << config::audio.virtual_sink;
      }

      return sink;
    }

    bool is_sink_available(const std::string &sink) override {
      const auto match_list = match_all_fields(utf_utils::from_utf8(sink));
      const auto matched = find_device_id(match_list);
      return static_cast<bool>(matched);
    }

    /**
     * @brief Extract virtual audio sink information possibly encoded in the sink name.
     * @param sink The sink name
     * @return A pair of device_id and format reference if the sink name matches
     *         our naming scheme for virtual audio sinks, `std::nullopt` otherwise.
     */
    std::optional<std::pair<std::wstring, std::reference_wrapper<const format_t>>> extract_virtual_sink_info(const std::string &sink) {
      // Encoding format:
      // [virtual-(format name)]device_id
      std::string current = sink;
      auto prefix = "virtual-"sv;
      if (current.find(prefix) == 0) {
        current = current.substr(prefix.size(), current.size() - prefix.size());

        for (const auto &format : formats) {
          auto &name = format.name;
          if (current.find(name) == 0) {
            auto device_id = utf_utils::from_utf8(current.substr(name.size(), current.size() - name.size()));
            return std::make_pair(device_id, std::reference_wrapper(format));
          }
        }
      }

      return std::nullopt;
    }

    /**
     * @brief Create a microphone capture stream for the requested layout.
     *
     * @param mapping Opus channel mapping table for the requested layout.
     * @param channels Number of audio channels in the stream.
     * @param sample_rate Audio sample rate in hertz.
     * @param frame_size Number of samples captured per audio frame.
     * @param continuous_audio Continuous audio.
     * @param host_audio_enabled Whether host playback should remain enabled during capture.
     * @return Microphone capture object for the requested audio layout.
     */
    std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, [[maybe_unused]] bool host_audio_enabled) override {
      std::string assigned;
      {
        std::lock_guard lock {assigned_mutex};
        assigned = assigned_sink;
      }
      const auto target = capture_target(assigned, config::audio.sink, [this](const std::string &sink) {
        return sink_device_id(sink);
      });

      if (target.missing()) {
        if (!chosen_sink_missing.exchange(true)) {
          BOOST_LOG(warning) << "Audio sink ["sv << target.sink << "] isn't available, so the default device is captured until it's back"sv;
        }
      } else if (chosen_sink_missing.exchange(false)) {
        BOOST_LOG(info) << "Audio sink ["sv << target.sink << "] is back"sv;
        if (!assigned.empty()) {
          // Windows gave the default to another device meanwhile, and applications with it.
          set_sink(assigned);
        }
      }

      auto mic = std::make_unique<mic_wasapi_t>();

      if (mic->init(sample_rate, frame_size, channels, continuous_audio, target)) {
        return nullptr;
      }

      if (target.missing()) {
        mic->chosen_endpt_back_cb = [this, sink = target.sink] {
          return !sink_device_id(sink).empty();
        };
      } else if (extract_virtual_sink_info(assigned)) {
        // If this is a virtual sink, set a callback that will change the sink back if it's changed
        mic->default_endpt_changed_cb = [this, target] {
          // Setting the sink is reported as a change of default too, and must not lead to another.
          endpoint_roles_t roles {policy, device_enum, eRender};
          if (read_roles(roles) == role_ids_t {target.device_id, target.device_id, target.device_id}) {
            return;
          }

          BOOST_LOG(info) << "Resetting sink to ["sv << target.sink << "] after default changed";
          set_sink(target.sink);
        };
      }

      return mic;
    }

    /**
     * @brief Find the endpoint a sink name stands for.
     *
     * @param sink Virtual sink name, or a device's ID or name.
     * @return Endpoint ID, or empty when the endpoint isn't active.
     */
    std::wstring sink_device_id(const std::string &sink) {
      if (const auto virtual_sink_info = extract_virtual_sink_info(sink)) {
        const auto &device_id = virtual_sink_info->first;
        return active_device(device_enum, device_id) ? device_id : std::wstring {};
      }

      const auto matched = find_device_id(match_all_fields(utf_utils::from_utf8(sink)));
      return matched ? matched->second : std::wstring {};
    }

    /**
     * If the requested sink is a virtual sink, meaning no speakers attached to
     * the host, then we can seamlessly set the format to stereo and surround sound.
     *
     * Any virtual sink detected will be prefixed by:
     *    virtual-(format name)
     * If it doesn't contain that prefix, then the format will not be changed
     * @param sink Audio sink name to route or capture.
     * @return Status from updating format.
     */
    std::optional<std::wstring> set_format(const std::string &sink) {
      if (sink.empty()) {
        return std::nullopt;
      }

      auto virtual_sink_info = extract_virtual_sink_info(sink);

      if (!virtual_sink_info) {
        // Sink name does not begin with virtual-(format name), hence it's not a virtual sink
        // and we don't want to change playback format of the corresponding device.
        // Also need to perform matching, sink name is not necessarily device_id in this case.
        auto matched = find_device_id(match_all_fields(utf_utils::from_utf8(sink)));
        if (matched) {
          return matched->second;
        } else {
          BOOST_LOG(error) << "Couldn't find audio sink " << sink;
          return std::nullopt;
        }
      }

      // When switching to a Steam virtual speaker device, try to retain the bit depth of the
      // default audio device. Switching from a 16-bit device to a 24-bit one has been known to
      // cause glitches for some users.
      int wanted_bits_per_sample = 32;
      auto current_default_dev = default_device(device_enum);
      if (current_default_dev) {
        audio::prop_t prop;
        prop_var_t current_device_format;

        if (SUCCEEDED(current_default_dev->OpenPropertyStore(STGM_READ, &prop)) && SUCCEEDED(prop->GetValue(PKEY_AudioEngine_DeviceFormat, &current_device_format.prop))) {
          // Only a WAVEFORMATEXTENSIBLE has wValidBitsPerSample. A plain WAVEFORMATEX blob is
          // 18 bytes, so reading that field from one runs past its end and picks up whatever
          // follows, which then matches none of the virtual sink's formats.
          const auto &blob = current_device_format.prop.blob;
          const bool is_blob = current_device_format.prop.vt == VT_BLOB && blob.pBlobData;
          if (is_blob && blob.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) &&
              ((const WAVEFORMATEX *) blob.pBlobData)->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            wanted_bits_per_sample = ((const WAVEFORMATEXTENSIBLE *) blob.pBlobData)->Samples.wValidBitsPerSample;
            BOOST_LOG(info) << "Virtual audio device will use "sv << wanted_bits_per_sample << "-bit to match default device"sv;
          } else if (is_blob && blob.cbSize >= sizeof(WAVEFORMATEX)) {
            wanted_bits_per_sample = ((const WAVEFORMATEX *) blob.pBlobData)->wBitsPerSample;
            BOOST_LOG(info) << "Virtual audio device will use "sv << wanted_bits_per_sample << "-bit to match default device"sv;
          }
        }
      }

      auto &device_id = virtual_sink_info->first;
      auto &waveformats = virtual_sink_info->second.get().virtual_sink_waveformats;
      for (const auto &waveformat : waveformats) {
        // We're using completely undocumented and unlisted API,
        // better not pass objects without copying them first.
        auto device_id_copy = device_id;
        auto waveformat_copy = waveformat;
        auto waveformat_copy_pointer = reinterpret_cast<WAVEFORMATEX *>(&waveformat_copy);

        if (wanted_bits_per_sample != waveformat.Samples.wValidBitsPerSample) {
          continue;
        }

        WAVEFORMATEXTENSIBLE p {};
        if (SUCCEEDED(policy->SetDeviceFormat(device_id_copy.c_str(), waveformat_copy_pointer, (WAVEFORMATEX *) &p))) {
          BOOST_LOG(info) << "Changed virtual audio sink format to " << logging::bracket(waveformat_to_pretty_string(waveformat));
          return device_id;
        }
      }

      BOOST_LOG(error) << "Couldn't set virtual audio sink waveformat";
      return std::nullopt;
    }

    /**
     * @brief Update the sink value on the backend.
     *
     * @param sink Audio sink name to route or capture.
     * @return 0 when the sink was set, or isn't there yet; the number of failed roles or -1 otherwise.
     */
    int set_sink(const std::string &sink) override {
      if (sink_device_id(sink).empty()) {
        // microphone() captures the default device until it's there, and then sets it.
        std::lock_guard lock {assigned_mutex};
        assigned_sink = sink;
        return 0;
      }

      auto device_id = set_format(sink);
      if (!device_id) {
        return -1;
      }

      {
        std::lock_guard lock {assigned_mutex};
        if (assigned_device_id.empty()) {
          endpoint_roles_t roles {policy, device_enum, eRender};
          host_device_ids = read_roles(roles);
        }
        // Set even if a role below fails, because the others still have to be put back.
        assigned_device_id = *device_id;
        // Kept to set it back after another application changes it, and for other streams
        // to capture. Not before its format was accepted, or they'd capture a sink that
        // nothing plays into.
        assigned_sink = sink;
      }

      int failure {};
      for (int x = 0; x < (int) ERole_enum_count; ++x) {
        auto status = policy->SetDefaultEndpoint(device_id->c_str(), (ERole) x);
        if (status) {
          // Depending on the format of the string, we could get either of these errors
          if (status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || status == E_INVALIDARG) {
            BOOST_LOG(warning) << "Audio sink not found: "sv << sink;
          } else {
            BOOST_LOG(warning) << "Couldn't set ["sv << sink << "] to role ["sv << x << "]: 0x"sv << util::hex(status).to_string_view();
          }

          ++failure;
        }
      }

      return failure;
    }

    /**
     * @brief Give each role back the device it had before set_sink().
     *
     * A role that was changed since, by hand or by another application, is left alone.
     * One whose device is gone gets another role's.
     *
     * @param sink Used for every role when no previous devices are known.
     * @return 0 when no role is left on the stream's sink, nonzero otherwise.
     */
    int restore_sink(const std::string &sink) override {
      role_ids_t previous;
      std::wstring applied;
      {
        std::lock_guard lock {assigned_mutex};
        previous = host_device_ids;
        applied = assigned_device_id;
      }
      if (applied.empty()) {
        return 0;  // set_sink() never changed a role.
      }
      if (previous == role_ids_t {}) {
        previous.fill(sink_device_id(sink));
      }

      endpoint_roles_t roles {policy, device_enum, eRender};
      const auto restored = restore_or_share_roles(roles, previous, applied);

      int failure {};
      for (std::size_t role = 0; role < role_count; ++role) {
        if (restored.ids[role].empty()) {
          ++failure;
        } else if (!restored.pending[role].empty()) {
          BOOST_LOG(info) << "Playback device ["sv << utf_utils::to_utf8(restored.pending[role]) << "] isn't available, so role ["sv << role << "] gets ["sv << utf_utils::to_utf8(restored.ids[role]) << ']';
        }
      }
      if (failure) {
        BOOST_LOG(warning) << "Couldn't restore a default playback device for "sv << failure << " of "sv << role_count << " roles"sv;
      }
      return failure;
    }

    /**
     * @brief Enumerates supported match field options.
     */
    enum class match_field_e {
      device_id,  ///< Match device_id
      device_friendly_name,  ///< Match endpoint friendly name
      adapter_friendly_name,  ///< Match adapter friendly name
      device_description,  ///< Match endpoint description
    };

    /**
     * @brief List of format fields used to compare audio formats.
     */
    using match_fields_list_t = std::vector<std::pair<match_field_e, std::wstring>>;
    /**
     * @brief One matched audio-format field and its expected value.
     */
    using matched_field_t = std::pair<match_field_e, std::wstring>;

    /**
     * @brief Build matching fields for Steam Streaming Speakers.
     *
     * @return Field list used to identify Steam's virtual speaker endpoint.
     */
    audio_control_t::match_fields_list_t match_steam_speakers() {
      return {
        {match_field_e::adapter_friendly_name, L"Steam Streaming Speakers"}
      };
    }

    /**
     * @brief Build matching fields for the Steam Streaming Microphone.
     *
     * @return Field list used to identify Steam's virtual microphone endpoint.
     */
    audio_control_t::match_fields_list_t match_steam_microphone() {
      return {
        {match_field_e::adapter_friendly_name, L"Steam Streaming Microphone"}
      };
    }

    /**
     * @brief Build matching fields that all contain the same endpoint name.
     *
     * @param name Endpoint name or identifier to match across all fields.
     * @return Field list requiring every supported endpoint field to match the name.
     */
    audio_control_t::match_fields_list_t match_all_fields(const std::wstring &name) {
      return {
        {match_field_e::device_id, name},  // {0.0.0.00000000}.{29dd7668-45b2-4846-882d-950f55bf7eb8}
        {match_field_e::device_friendly_name, name},  // Digital Audio (S/PDIF) (High Definition Audio Device)
        {match_field_e::device_description, name},  // Digital Audio (S/PDIF)
        {match_field_e::adapter_friendly_name, name},  // High Definition Audio Device
      };
    }

    /**
     * @brief Search for currently present audio device_id using multiple match fields.
     * @param match_list Pairs of match fields and values
     * @param flow Endpoint direction to search: eRender for sinks, eCapture for sources.
     * @return Optional pair of matched field and device_id
     */
    std::optional<matched_field_t> find_device_id(const match_fields_list_t &match_list, EDataFlow flow = eRender) {
      if (match_list.empty()) {
        return std::nullopt;
      }

      collection_t collection;
      auto status = device_enum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't enumerate: [0x"sv << util::hex(status).to_string_view() << ']';
        return std::nullopt;
      }

      UINT count = 0;
      collection->GetCount(&count);

      std::vector<std::wstring> matched(match_list.size());
      for (auto x = 0; x < count; ++x) {
        // An endpoint can go away between GetCount and here, or refuse its property store
        // while it changes state. Each of these used to be used unchecked, and a null
        // pointer took the host down.
        audio::device_t device;
        if (FAILED(collection->Item(x, &device)) || !device) {
          continue;
        }

        audio::wstring_t wstring_id;
        if (FAILED(device->GetId(&wstring_id)) || !wstring_id) {
          continue;
        }
        std::wstring device_id = wstring_id.get();

        audio::prop_t prop;
        if (FAILED(device->OpenPropertyStore(STGM_READ, &prop)) || !prop) {
          continue;
        }

        prop_var_t adapter_friendly_name;
        prop_var_t device_friendly_name;
        prop_var_t device_desc;

        prop->GetValue(PKEY_Device_FriendlyName, &device_friendly_name.prop);
        prop->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter_friendly_name.prop);
        prop->GetValue(PKEY_Device_DeviceDesc, &device_desc.prop);

        for (size_t i = 0; i < match_list.size(); i++) {
          if (matched[i].empty()) {
            const wchar_t *match_value = nullptr;
            switch (match_list[i].first) {
              case match_field_e::device_id:
                match_value = device_id.c_str();
                break;

              // pwszVal is only a string when the property says it is one. A device that
              // lacks a property leaves it VT_EMPTY, and one that stores another type would
              // have its payload read as a pointer.
              case match_field_e::device_friendly_name:
                match_value = device_friendly_name.prop.vt == VT_LPWSTR ? device_friendly_name.prop.pwszVal : nullptr;
                break;

              case match_field_e::adapter_friendly_name:
                match_value = adapter_friendly_name.prop.vt == VT_LPWSTR ? adapter_friendly_name.prop.pwszVal : nullptr;
                break;

              case match_field_e::device_description:
                match_value = device_desc.prop.vt == VT_LPWSTR ? device_desc.prop.pwszVal : nullptr;
                break;
            }
            if (match_value && std::wcscmp(match_value, match_list[i].second.c_str()) == 0) {
              matched[i] = device_id;
            }
          }
        }
      }

      for (size_t i = 0; i < match_list.size(); i++) {
        if (!matched[i].empty()) {
          return matched_field_t(match_list[i].first, matched[i]);
        }
      }

      return std::nullopt;
    }

    /**
     * @brief Resets the default audio device from Steam Streaming Speakers.
     */
    void reset_default_device() {
      // An earlier run can have stopped before it showed them again.
      endpoint_visibility_t left_hidden {policy, device_enum, utf_utils::from_utf8(statefile::load_hidden_speakers())};
      if (!show_if_left_hidden(left_hidden)) {
        BOOST_LOG(warning) << "The Steam Streaming Speakers are still disabled. Caracal tries again at its next start"sv;
        return;
      }

      auto matched_steam = find_device_id(match_steam_speakers());
      if (!matched_steam) {
        return;
      }
      const auto &steam_device_id = matched_steam->second;

      // Hide the Steam Streaming Speakers for a moment, so Windows picks something else.
      endpoint_roles_t roles {policy, device_enum, eRender};
      endpoint_visibility_t visibility {policy, device_enum, steam_device_id};
      if (move_roles_off(roles, steam_device_id, visibility)) {
        BOOST_LOG(info) << "Successfully reset default audio device"sv;
      }
    }

#ifdef STEAM_DRIVER_SUBDIR
    /**
     * @brief Install one Steam audio driver, then restore the default device.
     *
     * @param driver Which of the two drivers to install.
     * @param inf_path Full path of its .inf, already verified to exist.
     * @param error_message Set to a plain-English reason naming the device on failure.
     * @return `true` when the driver is installed and bound to a device.
     */
    bool install_steam_audio_driver(const steam_audio_driver_t &driver, const std::wstring &inf_path, std::string &error_message) {
      // MinGW's libnewdev.a is missing UpdateDriverForPlugAndPlayDevicesW() even though the
      // headers have it, so we have to load it at runtime. It's Vista or later, so it will
      // always be available.
      auto newdev = LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!newdev) {
        error_message = "newdev.dll, the Windows driver-install library, failed to load";
        BOOST_LOG(error) << error_message;
        return false;
      }
      auto fg = util::fail_guard([newdev]() {
        FreeLibrary(newdev);
      });

      auto fn_UpdateDriverForPlugAndPlayDevicesW = (decltype(UpdateDriverForPlugAndPlayDevicesW) *) GetProcAddress(newdev, "UpdateDriverForPlugAndPlayDevicesW");
      if (!fn_UpdateDriverForPlugAndPlayDevicesW) {
        error_message = "UpdateDriverForPlugAndPlayDevicesW() is missing from newdev.dll";
        BOOST_LOG(error) << error_message;
        return false;
      }

      // The device has to exist before there is anything for the driver to
      // bind to. Both of these are root-enumerated: no bus ever reports them,
      // so ROOT\SteamStreamingMicrophone\0000 exists only because an installer
      // asked for it. Steam's installer asks; handing Windows the .inf on its
      // own does not, and it comes back having changed nothing. That is why a
      // machine with Steam's files still sitting on disk could not get its
      // microphone: there was no device, so every install was a no-op with an
      // error code on the end. The virtual display driver needs the same two
      // steps in the same order (caracal-setup.ps1, step 7).
      // Counted without DIGCF_PRESENT, which is the whole point. A node that
      // has been registered but has no driver bound to it yet does not report
      // as present, so a present-only check says "nothing here" about a device
      // that is sitting right there. Creating a second node on top of it leaves
      // the PC with two complete Steam microphone cables, one named "Steam
      // Streaming Microphone" and one named "2- Steam Streaming Microphone".
      // Windows then binds the driver to both, both work, and which one an
      // application opens is whichever the enumerator happens to return first.
      if (steam_audio_device_count(driver.hardware_id, false) == 0 && !create_steam_audio_device(driver, error_message)) {
        BOOST_LOG(warning) << error_message;
        return false;
      }

      // Get the current default audio devices (if present)
      endpoint_roles_t roles {policy, device_enum, eRender};
      const auto old_default_ids = read_roles(roles);

      BOOL reboot_required = FALSE;
      if (!fn_UpdateDriverForPlugAndPlayDevicesW(nullptr, driver.hardware_id, inf_path.c_str(), INSTALLFLAG_FORCE, &reboot_required)) {
        error_message = describe_driver_install_error(driver, GetLastError());
        BOOST_LOG(warning) << error_message;
        return false;
      }

      BOOST_LOG(info) << "Successfully installed the "sv << driver.display_name << " driver"sv;

      // Wait for 5 seconds to allow the audio subsystem to reconfigure things before
      // modifying the default audio device or enumerating devices again.
      Sleep(5000);

      // Say so when there is more than one. A duplicate is not fatal and both
      // halves work, so nothing here fails; the problem is that it is silent.
      // Two devices with the same name differ only by a "2- " prefix Windows
      // adds, and audio written into one cable's playback side comes out of
      // that cable's recording side and no other. Anything looking the device
      // up by name can pick the wrong one and get silence with no error.
      auto node_count = steam_audio_device_count(driver.hardware_id, false);
      if (node_count > 1) {
        BOOST_LOG(warning) << "There are now "sv << node_count << " "sv << driver.display_name
                           << " devices on this machine. Windows names the extra ones \"2- "sv
                           << driver.display_name << "\" and so on. Remove the duplicates with "sv
                           << "pnputil /remove-device, keeping one, or applications may open a "sv
                           << "different one than Caracal writes to."sv;
      }

      // If there were previous default devices, restore them as the default output
      // devices just in case installing the new one changed them.
      assign_roles(roles, old_default_ids);

      if (reboot_required) {
        BOOST_LOG(info) << "Windows wants a reboot to finish installing the "sv << driver.display_name << " driver"sv;
      }

      return true;
    }
#endif

    /**
     * @brief Initialize Windows audio policy interfaces.
     *
     * @return 0 on success; nonzero or negative platform status on failure.
     */
    int init() {
      auto status = CoCreateInstance(
        CLSID_CPolicyConfigClient,
        nullptr,
        CLSCTX_ALL,
        IID_IPolicyConfig,
        (void **) &policy
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create audio policy config: [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator: [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      return 0;
    }

    /**
     * @brief Destroy the Windows audio control.
     */
    ~audio_control_t() override {
    }

    policy_t policy;  ///< Windows policy configuration interface used to switch default audio devices.
    audio::device_enum_t device_enum;  ///< Device enumerator used to query and watch audio endpoints.
    std::mutex assigned_mutex;  ///< Guards the three below, which every stream's capture thread uses.
    std::string assigned_sink;  ///< Sink last given to set_sink().
    std::wstring assigned_device_id;  ///< Device set_sink() last gave the roles.
    role_ids_t host_device_ids;  ///< Each role's device before set_sink() first changed it.
    std::atomic_bool chosen_sink_missing {false};  ///< Whether the default device stands in for the chosen sink.
  };
}  // namespace platf::audio

namespace platf {

  // It's not big enough to justify it's own source file :/
  namespace dxgi {
    /**
     * @brief Initialize the Windows audio-control backend.
     *
     * @return 0 on success; nonzero or negative platform status on failure.
     */
    int init();
  }  // namespace dxgi

  std::unique_ptr<audio_control_t> audio_control() {
    auto control = std::make_unique<audio::audio_control_t>();

    if (control->init()) {
      return nullptr;
    }

    // Caracal: no automatic driver install. Upstream installed the Steam
    // Streaming Speakers here on first run when the sink was absent; Caracal
    // installs extensions on request only, through steam_audio::install().

    return control;
  }

  std::unique_ptr<deinit_t> init() {
    if (dxgi::init()) {
      return nullptr;
    }

    // Initialize COM
    auto co_init = std::make_unique<platf::audio::co_init_t>();

    // If Steam Streaming Speakers are currently the default audio device,
    // change the default to something else (if another device is available).
    audio::audio_control_t audio_ctrl;
    if (audio_ctrl.init() == 0) {
      audio_ctrl.reset_default_device();
    }

    // A stream that crashed, or ended while the previous device was away, leaves the
    // Streaming Microphone as the default recording device. Nothing plays into it now.
    steam_audio::restore_recording_default();

    // Put the Streaming Microphone into the one format the client sends, once,
    // here rather than at stream time. Doing it while nothing has the endpoint
    // open is the only moment Windows reliably accepts the change, and it means
    // the steady state has nothing to convert.
    steam_audio::prepare_microphone();

    return co_init;
  }
}  // namespace platf

namespace platf::steam_audio {

  const device_status_t &device_of(const status_t &status, device_e device) {
    return device == device_e::speakers ? status.speakers : status.microphone;
  }

#ifdef STEAM_DRIVER_SUBDIR

  /**
   * @brief Pick the driver description for one device.
   *
   * @param device Device to describe.
   * @return Its file names, hardware id and display name.
   */
  static const steam_audio_driver_t &driver_of(device_e device) {
    return device == device_e::speakers ? STEAM_SPEAKERS_DRIVER : STEAM_MICROPHONE_DRIVER;
  }

  /**
   * @brief Expand the Steam driver folder path for the running system.
   *
   * @return Expanded folder path, e.g. C:\Program Files (x86)\Common Files\Steam\drivers\Windows10\x64.
   */
  static std::wstring expanded_driver_dir() {
    WCHAR dir[MAX_PATH] = {};
    ExpandEnvironmentStringsW(STEAM_AUDIO_DRIVER_DIR, dir, ARRAYSIZE(dir));
    return dir;
  }

  /**
   * @brief The folder Caracal's own copies of the two drivers ship in.
   *
   * @return third-party\steam-audio-drivers beside the host binary.
   */
  static std::filesystem::path packaged_driver_dir() {
    return platf::appdata().parent_path() / "third-party" / CARACAL_AUDIO_DRIVER_DIR;
  }

  /**
   * @brief Say why a device cannot be installed when neither copy of its driver exists.
   *
   * @param driver Driver with no source on disk.
   * @param steam_dir Steam's driver folder.
   * @param packaged_dir Caracal's driver folder.
   * @return One sentence naming the file and both folders.
   */
  static std::string no_source_reason(const steam_audio_driver_t &driver, const std::filesystem::path &steam_dir, const std::filesystem::path &packaged_dir) {
    return std::format(
      "{} is not in {}, and Caracal has no copy of it in {}. Install Steam on this PC, then try again.",
      utf_utils::to_utf8(std::wstring {driver.inf}),
      utf_utils::to_utf8(steam_dir.wstring()),
      utf_utils::to_utf8(packaged_dir.wstring())
    );
  }

  /**
   * @brief Put Caracal's copy of one driver where Steam would have kept it.
   *
   * Installing from the folder Steam uses means there is one place to read
   * whichever copy got there first, and it keeps Windows' idea of where this
   * driver lives the same on a machine with Steam and a machine without. Only
   * reached when Steam's .inf is gone, so a .sys or .cat still lying beside it
   * belongs to the copy that went away and is replaced rather than kept.
   *
   * @param driver Driver to stage.
   * @param from Caracal's driver folder.
   * @param to Steam's driver folder, created if absent.
   * @param error_message Set to a plain-English reason on failure.
   * @return `true` when all three files are in place.
   */
  static bool stage_packaged_driver(const steam_audio_driver_t &driver, const std::filesystem::path &from, const std::filesystem::path &to, std::string &error_message) {
    std::error_code ec;
    std::filesystem::create_directories(to, ec);
    if (ec) {
      error_message = std::format("Could not create {}: {}", utf_utils::to_utf8(to.wstring()), ec.message());
      return false;
    }

    // The .sys and the .cat matter as much as the .inf: the .inf names both,
    // and Windows refuses a package whose catalog is missing.
    for (const auto file : {driver.inf, driver.sys, driver.cat}) {
      std::filesystem::copy_file(from / file, to / file, std::filesystem::copy_options::overwrite_existing, ec);
      if (ec) {
        error_message = std::format(
          "Could not copy {} into {}: {}",
          utf_utils::to_utf8(std::wstring {file}),
          utf_utils::to_utf8(to.wstring()),
          ec.message()
        );
        return false;
      }
    }

    BOOST_LOG(info) << "Staged Caracal's copy of the "sv << driver.display_name << " driver in "sv << utf_utils::to_utf8(to.wstring());
    return true;
  }

  status_t status() {
    status_t result {};

    auto steam_dir = std::filesystem::path {expanded_driver_dir()};
    auto packaged_dir = packaged_driver_dir();
    result.driver_dir = utf_utils::to_utf8(steam_dir.wstring());
    result.packaged_dir = utf_utils::to_utf8(packaged_dir.wstring());

    std::error_code ec;
    for (auto device : {device_e::speakers, device_e::microphone}) {
      const auto &driver = driver_of(device);
      auto &device_result = device == device_e::speakers ? result.speakers : result.microphone;

      device_result.source_present = std::filesystem::exists(steam_dir / driver.inf, ec) ||
                                     std::filesystem::exists(packaged_dir / driver.inf, ec);
      if (!device_result.source_present) {
        device_result.blocked = no_source_reason(driver, steam_dir, packaged_dir);
      }
    }

    // COM for this thread only; balanced on scope exit. The control's
    // enumerator finds the speakers among the render endpoints and the
    // microphone among the capture endpoints.
    audio::co_init_t co;
    audio::audio_control_t control;
    if (control.init()) {
      result.error = "Windows audio device enumeration is unavailable";
      return result;
    }

    result.speakers.present = control.find_device_id(control.match_steam_speakers()).has_value();
    result.microphone.present = control.find_device_id(control.match_steam_microphone(), eCapture).has_value();

    return result;
  }

  namespace {

    /// Cushion written into the render buffer before playback starts, and the
    /// shallowest the adaptive cushion will ever go back to. Three packets'
    /// worth: enough to absorb a late one without being audible as delay.
    constexpr int PREROLL_MS = 60;
    /// What one client packet is. The client sends 20 ms frames; the cushion
    /// steps are expressed in packets because a starvation is always some whole
    /// number of packets' worth of audio that did not arrive in time.
    constexpr int MIC_PACKET_MS = 20;
    /// Added to the cushion when the render buffer runs dry. One packet, and
    /// deliberately twice the decay step: a starvation is hard evidence about
    /// this link, a quiet stretch is only the absence of evidence, so the
    /// cushion believes the bad news twice as fast as the good.
    constexpr int MIC_CUSHION_GROWTH_MS = MIC_PACKET_MS;
    /// Given back, half a packet at a time, once the link has behaved for
    /// MIC_CUSHION_DECAY_PACKETS in a row.
    constexpr int MIC_CUSHION_DECAY_MS = MIC_PACKET_MS / 2;
    /// Roughly a minute of clean writes at 50 packets a second before any of
    /// the cushion is given back. A cushion is only worth what it holds across
    /// the gaps between dropouts, so the decay window has to be longer than
    /// those gaps are; on the playback side ten seconds was measured to decay
    /// as fast as the link starved and simply oscillated.
    constexpr std::uint64_t MIC_CUSHION_DECAY_PACKETS = 3000;
    /// Standing depth above the cushion that is treated as latency worth giving
    /// back. Half a packet, and it used to be a whole one. The quantity it is
    /// compared against is now the windowed floor rather than the instantaneous
    /// padding, so the arrival sawtooth has already been taken out of it and the
    /// margin only has to cover the measurement, not the jitter.
    constexpr int MIC_TRIM_MARGIN_MS = MIC_PACKET_MS / 2;
    /// Standing depth above the cushion at which a whole packet is worth
    /// dropping, which is only done to a packet quiet enough that the hole is
    /// inaudible. Three packets: past this, the trim alone would take several
    /// seconds to give the delay back.
    constexpr int MIC_DROP_MARGIN_MS = 3 * MIC_PACKET_MS;
    /// Packets the standing excess is spread over when trimming it away. Fifty
    /// 20 ms packets is one second, so a depth that has ratcheted above the
    /// cushion aims to be back at it a second later.
    ///
    /// The number this replaces was one frame per packet, whatever the excess.
    /// That is 50 frames a second, 1.04 ms of latency shed per second of stream,
    /// against a single starvation putting 100 ms in at once. Measured over a
    /// 105 second run it gave back 54 ms while 1200 ms went in, so the depth
    /// only ever climbed, reached the 200 ms render buffer, and stayed pinned
    /// there dropping whole packets.
    constexpr std::uint64_t MIC_TRIM_PACKETS = 50;
    /// The most one packet is shortened by, in thousandths of that packet.
    ///
    /// Twenty per mille is 19 frames of a 960-frame packet, 0.40 ms, and it is
    /// spliced with a crossfade of the same length rather than truncated, so
    /// what it does to the signal is a 2 percent time compression for one packet
    /// and not a step. 0.40 ms is shorter than one pitch period of any human
    /// voice: an 85 Hz male fundamental is 11.8 ms and a 255 Hz female one is
    /// 3.9 ms, so at most a tenth of a cycle goes and the crossfade covers the
    /// join. The rate change it implies, 2 percent, is a third of a semitone,
    /// and it is applied to single packets rather than held, so there is no
    /// sustained pitch shift to hear.
    ///
    /// It bounds the shed rate at 19 frames x 50 packets = 950 frames a second,
    /// 19.8 ms of latency per second, 19 times the frame-per-packet rate it
    /// replaces. The 100 ms a starvation inserts is gone in 5.1 seconds instead
    /// of 96.
    constexpr int MIC_TRIM_MAX_PERMILLE = 20;
    /// The most a packet is shortened by to make it fit when the render buffer
    /// has no room for all of it, in thousandths of that packet.
    ///
    /// 125 per mille is 120 frames, 2.5 ms, six times the ordinary trim. It is
    /// audible as a slight dulling of one syllable if it lands mid-word, which
    /// is why it is not the ordinary rate, and it is what happens instead of
    /// discarding the whole 20 ms packet. A 2.5 ms squeeze shortens a phoneme;
    /// a 20 ms hole removes its onset, and 52 of those over 105 seconds is what
    /// the user heard as the microphone cutting out.
    constexpr int MIC_SQUEEZE_MAX_PERMILLE = 125;
    /// Packets in the window the depth floor and the arrival burst are measured
    /// over. 25 packets is half a second, which spans six of the client's 85 ms
    /// arrival bursts, so the floor is a real trough and not one sample of a
    /// sawtooth. The estimate is a hopping minimum over one to two windows, so
    /// it always covers at least half a second and never more than one.
    constexpr std::uint64_t MIC_DEPTH_WINDOW_PACKETS = 25;
    /// A packet peaking below this is room noise or a gap between words, so
    /// trimming or dropping it is inaudible.
    ///
    /// 0.002, about -54 dBFS. One client's speech peaked at 0.024 for a whole
    /// run, so at a threshold of 0.02 most of a normal speaking voice read as
    /// "quiet": 886 of 8500 packets were dropped as silence, 18 seconds of
    /// make-up silence went in over 170, and the result skipped audibly. The
    /// threshold has to sit under the quietest speech, not under the loudest,
    /// because what it is looking for is the gap between words.
    constexpr float MIC_QUIET_PEAK = 0.002f;
    /// Silence longer than this means the client stopped sending, not that the
    /// link stuttered. The buffer draining is then correct behaviour and must
    /// not ratchet the cushion up: a muted microphone would otherwise walk it
    /// to the ceiling and hold it there for the rest of the stream.
    constexpr int MIC_IDLE_GAP_MS = 250;
    /// Where the output limiter starts folding. Speech sits well below this;
    /// only codec overshoot reaches it.
    constexpr float LIMIT_THRESHOLD = 0.891f;  // -1 dBFS

    // ONE format, everywhere, for both pins of the virtual cable.
    //
    // The driver copies raw bytes between its render and capture pins with no
    // conversion of any kind, so the two only carry sound when they are set to
    // exactly the same thing. 48 kHz mono is that thing: 48 kHz is Opus's own
    // decode rate, so nothing is ever resampled, and mono is what the client
    // sends and what a microphone is, so nothing is duplicated either. See
    // mic_pin_formats() for the sample width, which is not a free choice. The
    // rate is MIC_SAMPLE_RATE, in mic_decoder.h.
    constexpr WORD MIC_CHANNELS = 1;  ///< A microphone is mono.

    /// Roughly half a second of 20 ms packets. Past this the link is not
    /// keeping up and holding more only adds delay to what finally plays.
    constexpr std::size_t MIC_QUEUE_DEPTH = 25;
    /// Shortest gap between two warnings about microphone playback problems.
    constexpr auto MIC_WARNING_INTERVAL = std::chrono::seconds(30);

    /**
     * @brief The formats the Streaming Microphone's pins will actually take,
     *        best first.
     *
     * Integer PCM, not float: a float format is always refused. Measured
     * against both pins with IPolicyConfig::SetDeviceFormat, one call per
     * process so that no result depends on an earlier call:
     *
     *     48000 Hz 1 ch 32-bit float   0x88890008  AUDCLNT_E_UNSUPPORTED_FORMAT
     *     48000 Hz 2 ch 32-bit float   0x88890008
     *     48000 Hz 1 ch 16-bit PCM     S_OK
     *     48000 Hz 1 ch 24-bit PCM     S_OK
     *     48000 Hz 1 ch 32-bit PCM     S_OK
     *     48000 Hz 2 ch 16/24/32 PCM   S_OK
     *     44100 Hz 1 ch 16-bit PCM     S_OK
     *
     * Rate, channel count and bit depth were all accepted freely. The one
     * thing the endpoint refuses is KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, at any
     * rate and any channel count. Nothing about init() time was ever involved:
     * the same call refuses the same format from a fresh process with the
     * endpoint idle, and accepts a PCM format just as readily at launch as
     * during a stream. A device format is what the driver's pin runs, and this
     * driver's pins run integers.
     *
     * Float is still what this sink writes, because a shared-mode client always
     * writes the mix format and the mix format is always 32-bit float. Windows
     * converts float to the pin's integers on the way in and back to float on
     * the way out, symmetrically, on both ends of the cable. That conversion is
     * not optional and never was.
     *
     * 16-bit first: it is what Steam's own driver installs the recording pin
     * with, 96 dB of range for speech that is already limited to -1 dBFS, and
     * half the bytes through the driver's fixed 204800-byte FIFO, so the FIFO
     * holds 2.1 seconds instead of 1.1. The wider ones are only there in case a
     * later driver revision drops 16-bit; each was measured to be accepted.
     *
     * @return Candidate formats in preference order.
     */
    const std::vector<WAVEFORMATEXTENSIBLE> &mic_pin_formats() {
      // 48 kHz because that is what Opus decodes to, and mono because that is
      // what a microphone is and what the client sends.
      static const std::vector<WAVEFORMATEXTENSIBLE> formats {
        create_waveformat(sample_format_e::s16, MIC_CHANNELS, SPEAKER_FRONT_CENTER),
        create_waveformat(sample_format_e::s24, MIC_CHANNELS, SPEAKER_FRONT_CENTER),
        create_waveformat(sample_format_e::s32, MIC_CHANNELS, SPEAKER_FRONT_CENTER),
      };
      return formats;
    }

    /**
     * @brief Keeps the default recording devices the client microphone replaced in the state file.
     */
    class recording_default_record_t: public audio::role_record_t {
    public:
      std::optional<audio::role_loan_t> load() override {
        const auto undo = statefile::load_recording_default_undo();
        if (!undo) {
          BOOST_LOG(warning) << "Couldn't read which default recording devices to restore, so they stay as they are"sv;
          return std::nullopt;
        }
        return audio::role_loan_t {
          {
            utf_utils::from_utf8(undo->previous_console),
            utf_utils::from_utf8(undo->previous_multimedia),
            utf_utils::from_utf8(undo->previous_communications),
          },
          utf_utils::from_utf8(undo->applied),
        };
      }

      bool save(const audio::role_loan_t &loan) override {
        return statefile::save_recording_default_undo({
          utf_utils::to_utf8(loan.previous[eConsole]),
          utf_utils::to_utf8(loan.previous[eMultimedia]),
          utf_utils::to_utf8(loan.previous[eCommunications]),
          utf_utils::to_utf8(loan.applied),
        });
      }

      void clear() override {
        statefile::clear_recording_default_undo();
      }
    };

    /**
     * @brief Makes the Steam Streaming Microphone the default recording device while it exists.
     *
     * Applications that record from the default device then hear the client. Every
     * session with a microphone holds one, and they share the takeover. Created and
     * destroyed on a thread that has COM initialized. Nothing it does is worth ending the
     * stream for, so no exception leaves it.
     */
    class recording_default_t {
    public:
      /**
       * @brief Take over the default recording device.
       *
       * @param device_id The Streaming Microphone's recording endpoint.
       */
      explicit recording_default_t(const std::wstring &device_id) {
        try {
          std::lock_guard lock {mutex};
          if (control.init()) {
            return;
          }

          audio::endpoint_roles_t roles {control.policy, control.device_enum, eCapture};
          joined = true;  // Before join(), which counts this session even if it throws.
          if (takeover.join(roles, device_id, record)) {
            BOOST_LOG(info) << "The Steam Streaming Microphone is the default recording device until the client microphone closes"sv;
          }
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Couldn't make the Steam Streaming Microphone the default recording device: "sv << e.what();
        }
      }

      ~recording_default_t() {
        if (!joined) {
          return;
        }

        try {
          std::lock_guard lock {mutex};
          audio::endpoint_roles_t roles {control.policy, control.device_enum, eCapture};
          const auto restored = takeover.leave(roles, record);
          if (restored.count) {
            BOOST_LOG(info) << "Restored the default recording device"sv;
          }
          if (restored.pending != audio::role_ids_t {}) {
            BOOST_LOG(warning) << "Couldn't restore every default recording device. Caracal tries again after the next client microphone and at its next start"sv;
          }
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Couldn't restore the default recording device: "sv << e.what();
        }
      }

      recording_default_t(const recording_default_t &) = delete;
      recording_default_t &operator=(const recording_default_t &) = delete;

    private:
      static inline std::mutex mutex;
      static inline audio::role_takeover_t takeover;  ///< Guarded by `mutex`.

      audio::audio_control_t control;
      recording_default_record_t record;
      bool joined = false;
    };

    /**
     * @brief Writes decoded client microphone audio into the Steam virtual mic.
     */
    class wasapi_mic_sink_t: public mic_sink_t {
    public:
      ~wasapi_mic_sink_t() override {
        join_worker();
      }

      std::string stop() override {
        join_worker();
        // The worker has exited, so its counters are safe to read here.
        if (opens == 0) {
          return std::format("the device never played, {} packets discarded", discarded);
        }
        long mean_depth = depth_samples ? frames_to_ms(depth_sum / depth_samples) : 0;
        const auto &loss = decoder.loss();
        return std::format(
          "{} packets decoded, {} lost ones recovered + {} concealed, {} duplicate or out-of-order packets ignored, {} decode failures, {} write failures, {} starvations, {} late + {} quiet packets dropped, depth {} ms mean, {} ms peak, device reopened {} times, {} packets discarded while it was closed",
          dequeued, loss.recovered, loss.concealed, loss.late, decode_failed, write_failed, starvations, dropped_late, dropped_quiet, mean_depth, frames_to_ms(depth_peak), opens - 1, discarded
        );
      }

      bool submit(std::uint32_t sequence, const std::uint8_t *opus, std::size_t length) override {
        if (!opus || length == 0) {
          return false;
        }

        {
          std::lock_guard lock {mutex};
          if (stopping) {
            return false;
          }
          if (!playing) {
            // Held until the device opens, this would only be delay.
            ++discarded;
            return false;
          }
          dropped += queue.push(sequence, std::vector<std::uint8_t>(opus, opus + length));
        }
        wake.notify_one();
        return true;
      }

      /**
       * @brief Start the render thread, which opens the device on its own time.
       *
       * Opening takes up to a few hundred milliseconds, and retrying takes seconds. The
       * caller is on the way to starting the stream's audio, so it doesn't wait for either.
       *
       * @param error Set to a reason when the thread could not be created.
       * @return `true` when the thread is running.
       */
      bool start(std::string &error) {
        try {
          worker = std::thread {&wasapi_mic_sink_t::run, this};
        } catch (const std::system_error &e) {
          error = std::format("Windows would not create its thread ({})", e.code().value());
          return false;
        }
        return true;
      }

    private:
      /**
       * @brief Stop the render thread and wait for it to exit.
       */
      void join_worker() {
        {
          std::lock_guard lock {mutex};
          stopping = true;
        }
        wake.notify_all();
        if (worker.joinable()) {
          worker.join();
        }
      }

      /**
       * @brief Play until the session ends, reopening the device when it fails.
       *
       * Every COM object here is created and released on this thread, because
       * COM apartments are per-thread and the caller's thread is not this one.
       */
      void run() {
        audio::co_init_t co;

        if (auto opus_error = decoder.open(); opus_error != OPUS_OK) {
          BOOST_LOG(warning) << "Client microphone is off: the Opus decoder would not start (error "sv << opus_error << ')';
          return;
        }

        mic_reopen_t reopen;
        // Kept while the device is reopened, or every hiccup would switch applications
        // to another microphone and back.
        std::optional<recording_default_t> recording_default;
        while (true) {
          std::string failure;
          device_missing = false;
          bool ended = play(reopen, recording_default, failure);
          {
            std::lock_guard lock {mutex};
            playing = false;
            discarded += queue.size();
            queue.clear();
            ended = ended || stopping;
          }
          if (ended) {
            break;
          }

          // A device that was never there isn't coming back in the next few seconds. One
          // that has played may only be missing while its driver restarts.
          std::optional<std::chrono::milliseconds> delay;
          if (!device_missing || opens > 0) {
            delay = reopen.failed(std::chrono::steady_clock::now());
          }
          if (!delay) {
            BOOST_LOG(warning) << "Client microphone is off: "sv << failure;
            break;
          }
          BOOST_LOG(info) << "Client microphone isn't playing, trying again in "sv << delay->count() << " ms: "sv << failure;

          std::unique_lock lock {mutex};
          if (wake.wait_for(lock, *delay, [this]() {
                return stopping;
              })) {
            break;
          }
        }

        // submit() adds to this on the socket thread for as long as the sink is registered.
        std::size_t dropped_total = 0;
        {
          std::lock_guard lock {mutex};
          dropped_total = dropped;
        }
        if (dropped_total) {
          BOOST_LOG(warning) << "Client microphone dropped "sv << dropped_total
                             << " packets because the render queue was full"sv;
        }
      }

      /**
       * @brief Whether a WASAPI status means the client is dead and only a new one can play.
       *
       * The device was removed or changed format, the Windows audio service stopped, or
       * the audio engine took the client's resources back.
       *
       * @param status Status returned by an audio client.
       * @return `true` when the device has to be reopened.
       */
      static bool device_gone(HRESULT status) {
        return status == AUDCLNT_E_DEVICE_INVALIDATED ||
               status == AUDCLNT_E_SERVICE_NOT_RUNNING ||
               status == AUDCLNT_E_RESOURCES_INVALIDATED;
      }

      /**
       * @brief Count a failed write, and note it when the device has to be reopened.
       *
       * @param status Status the audio client returned.
       */
      void note_write_failure(HRESULT status) {
        ++write_failed;
        last_write_error = status;
        if (device_gone(status)) {
          lost_status = status;
        }
      }

      /**
       * @brief Open the device and pump decoded audio into it until something stops it.
       *
       * @param reopen Told when the device starts.
       * @param recording_default Filled in when the client's first packet arrives.
       * @param failure Set to a reason when the device failed.
       * @return `true` when the session ended, `false` when the device failed.
       */
      bool play(mic_reopen_t &reopen, std::optional<recording_default_t> &recording_default, std::string &failure) {
        audio::audio_client_t audio_client;
        audio::audio_render_t render_client;
        HANDLE buffer_event = nullptr;
        UINT32 buffer_frames = 0;

        // open_device creates the event partway through, so a later failure leaves it open.
        auto close_event = util::fail_guard([&buffer_event]() {
          if (buffer_event) {
            CloseHandle(buffer_event);
          }
        });

        if (!open_device(audio_client, render_client, buffer_event, buffer_frames, failure)) {
          return false;
        }

        // Whatever was decoded before the device failed is no longer what comes next.
        decoder.reset();
        lost_status = S_OK;

        // Prime the buffer before starting, and keep a cushion in it.
        //
        // Without this the render buffer runs at zero depth: a packet arrives
        // every 20 ms and the engine consumes exactly 20 ms in the same time,
        // so every scrap of network jitter leaves the engine pulling from an
        // empty buffer, and an empty buffer plays silence. Fifty small gaps a
        // second is amplitude modulation, which is why speech came out robotic
        // and unintelligible while room noise sounded completely normal: chop
        // noise up and it is still noise, chop up a voice and it stops being
        // one. The measured tell was `0 stalls` over 13000 packets, meaning the
        // buffer was never once full.
        //
        // This is the same cushion ``AudioEngineRenderer.RenderState`` keeps on
        // the playback side, for the same reason, and it is cheap: 60 ms of
        // silence up front costs 60 ms of added latency once, and after that
        // every packet tops the cushion back up as the engine drains it.
        //
        // 60 ms is only where it starts. The client's microphone clock and this
        // pin's clock are free-running and drift apart, and the network delivers
        // packets in bursts, so a fixed cushion is either too thin for the worst
        // minute of the stream or too thick for all the rest of it. From here on
        // the cushion adapts: see the depth bookkeeping in write_frames().
        cushion_floor_frames = (UINT32) ((std::uint64_t) out_rate * PREROLL_MS / 1000);
        // Half the buffer, and this is the hard stop rather than the working
        // one. Half of the 200 ms this device gives out is 100 ms of standing
        // delay, which is already more than a voice channel should carry, and it
        // was reached: eleven starvations at one packet of growth each walked
        // the cushion here inside the first minute of a 105 second run.
        //
        // What actually decides the ceiling now is cushion_limit(), which
        // subtracts the measured arrival burst. The buffer has to hold the
        // cushion and the burst at the same time, and a client landing five
        // packets at once puts 100 ms of its own on top of whatever the cushion
        // holds. 100 plus 100 is the whole buffer, which is why the depth peaked
        // at 199 ms of 200 and 52 packets went in the bin.
        cushion_ceiling_frames = std::max(cushion_floor_frames, buffer_frames / 2);
        cushion_frames = std::min(cushion_floor_frames, buffer_frames);
        cushion_growth_frames = (UINT32) ((std::uint64_t) out_rate * MIC_CUSHION_GROWTH_MS / 1000);
        cushion_decay_frames = (UINT32) ((std::uint64_t) out_rate * MIC_CUSHION_DECAY_MS / 1000);
        trim_margin_frames = (UINT32) ((std::uint64_t) out_rate * MIC_TRIM_MARGIN_MS / 1000);
        drop_margin_frames = (UINT32) ((std::uint64_t) out_rate * MIC_DROP_MARGIN_MS / 1000);

        // Measurements of a device that has since been closed say nothing about this one.
        clean_writes = 0;
        last_packet = {};
        depth_floor_current = DEPTH_UNSET;
        depth_floor_previous = DEPTH_UNSET;
        burst_peak_current = 0;
        burst_peak_previous = 0;
        depth_window_packets = 0;
        queued_packets = 0;
        resample_pos = 0;
        resample_prev = 0;

        prime_silence(render_client, buffer_frames, 0, cushion_frames);
        primed = true;

        if (auto status = audio_client->Start(); FAILED(status)) {
          failure = std::format("Windows would not start the Steam Streaming Microphone (0x{:x})", (std::uint32_t) status);
          return false;
        }
        auto stop_client = util::fail_guard([&audio_client]() {
          audio_client->Stop();
        });

        const auto started_at = std::chrono::steady_clock::now();
        reopen.started(started_at);
        if (++opens == 1) {
          warning_window_start = started_at;
        }
        {
          std::lock_guard lock {mutex};
          playing = true;
        }

        BOOST_LOG(info) << "Client microphone is playing into the Steam Streaming Microphone: "sv
                        << buffer_frames << "-frame buffer, "sv << PREROLL_MS << " ms primed, cushion "sv
                        << PREROLL_MS << " to "sv << frames_to_ms(cushion_ceiling_frames) << " ms"sv;

        while (true) {
          if (FAILED(lost_status)) {
            failure = std::format("Windows took the Steam Streaming Microphone away (0x{:x})", (std::uint32_t) lost_status);
            return false;
          }

          std::optional<mic_packet_t> packet;
          {
            std::unique_lock lock {mutex};
            // A timeout rather than a plain wait so the loop still notices
            // `stopping` if the client goes quiet without saying so.
            wake.wait_for(lock, std::chrono::milliseconds(100), [this]() {
              return stopping || !queue.empty();
            });
            if (stopping) {
              return true;
            }
            if (!queue.empty() && !recording_default) {
              // Not before the client sends something: the microphone is offered to every
              // client, and one that never uses it must not cost the PC its own. The switch
              // takes a while, so it comes before a packet is taken and the queue counted.
              lock.unlock();
              recording_default.emplace(recording_id);
              continue;
            }
            packet = queue.pop();
            if (packet) {
              // Read while the lock is already held, so the depth reported later
              // costs no second acquisition.
              queued_packets = queue.size();
            }
          }

          if (!packet) {
            // Nothing is written while the client is muted, so ask after the device here.
            // Otherwise the first words after a mute are lost to reopening it.
            UINT32 padding = 0;
            auto status = audio_client->GetCurrentPadding(&padding);
            if (device_gone(status)) {
              lost_status = status;
            }
            continue;
          }

          if (queued_packets > queued_peak) {
            queued_peak = queued_packets;
          }

          auto decoded = decoder.decode(*packet, [&](float *samples, int frames, std::size_t following) {
            following_frames = following;
            play_frame(audio_client, render_client, buffer_event, buffer_frames, samples, frames);
          });
          if (decoded == 0) {
            continue;
          }

          ++dequeued;
          if (decoded < 0) {
            // One bad packet is a gap, not a broken microphone.
            ++decode_failed;
            last_decode_error = decoded;
          }
          report();
        }
      }

      /**
       * @brief Level one decoded frame and write it into the device.
       *
       * Frames rebuilt for lost packets come through here too, one at a time, so the
       * depth control treats them as the packets they stand in for.
       *
       * @param audio_client Client of the open device.
       * @param render_client Render client to write through.
       * @param buffer_event Event the device signals when it has taken a buffer.
       * @param buffer_frames Size of the whole render buffer.
       * @param samples Decoded mono samples, changed in place.
       * @param frames How many.
       */
      void play_frame(audio::audio_client_t &audio_client, audio::audio_render_t &render_client,
                      HANDLE buffer_event, UINT32 buffer_frames, float *samples, int frames) {
        // Measure, then keep the signal inside unity.
        //
        // Opus decodes to float and is free to overshoot: a client peaking at
        // 0.87 came back at 1.0 here, and everything above unity is clipped
        // flat by the device, which is what turned loud syllables to
        // distortion while quiet passages stayed clean. Measured before the
        // limiter so the reported peak is what the decoder really produced.
        //
        // packet_peak is this packet alone, and it is what tells the depth
        // control whether dropping this packet would be audible. It comes for
        // free out of a loop that was already reading every sample.
        float packet_peak = 0;
        for (int i = 0; i < frames; ++i) {
          float magnitude = samples[i] < 0 ? -samples[i] : samples[i];
          if (magnitude > packet_peak) {
            packet_peak = magnitude;
          }
          signal_energy += (double) samples[i] * samples[i];
          ++signal_samples;
        }
        if (packet_peak > signal_peak) {
          signal_peak = packet_peak;
        }

        // Soft limiter, not a hard clamp. Below the threshold the curve is
        // the identity, so ordinary speech is untouched; above it the
        // remaining headroom is compressed along a curve that stays
        // continuous at the threshold and never reaches unity. Hard clamping
        // would stop the wraparound but keep the square edges that make the
        // distortion audible.
        for (int i = 0; i < frames; ++i) {
          float sample = samples[i];
          float magnitude = sample < 0 ? -sample : sample;
          if (magnitude > LIMIT_THRESHOLD) {
            float sign = sample < 0 ? -1.0f : 1.0f;
            float excess = magnitude - LIMIT_THRESHOLD;
            float headroom = 1.0f - LIMIT_THRESHOLD;
            samples[i] = sign * (LIMIT_THRESHOLD + headroom * (excess / (excess + headroom)));
            ++limited_samples;
          }
        }

        write_frames(audio_client, render_client, buffer_event, buffer_frames,
                     samples, (UINT32) frames, packet_peak);
      }

      /**
       * @brief Put one endpoint's gain at unity.
       *
       * Windows exposes this endpoint with a range running to +30 dB, and it
       * was found sitting at +11.6 dB, which is 3.8x. Client speech arriving at
       * -2 dBFS then lands at +10 dBFS and hard clips, while quiet room noise
       * passes through untouched: loud parts destroyed, ambient fine. It sounds
       * like a broken codec and is not one.
       *
       * Unity is the only correct setting here. This endpoint carries audio
       * that was already levelled on the client, and boosting it a second time
       * can only clip it. Nothing else uses the device, so nothing else has an
       * opinion about its gain.
       *
       * @param device_id Endpoint to set.
       */
     public:
      static void set_unity_gain(const std::wstring &device_id) {
        audio::device_enum_t enumerator;
        if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                    IID_IMMDeviceEnumerator, (void **) &enumerator)) || !enumerator) {
          return;
        }

        audio::device_t device;
        if (FAILED(enumerator->GetDevice(device_id.c_str(), &device)) || !device) {
          return;
        }

        audio::volume_t volume;
        if (FAILED(device->Activate(IID_IAudioEndpointVolume, CLSCTX_ALL, nullptr,
                                    (void **) &volume)) || !volume) {
          return;
        }

        float minimum = 0, maximum = 0, step = 0;
        if (FAILED(volume->GetVolumeRange(&minimum, &maximum, &step))) {
          return;
        }
        // A range that stops at unity has no boost to turn off.
        if (maximum <= 0.0f) {
          return;
        }

        float current = 0;
        volume->GetMasterVolumeLevel(&current);
        if (SUCCEEDED(volume->SetMasterVolumeLevel(0.0f, nullptr))) {
          auto &gain_log = current == 0.0f ? debug : info;
          BOOST_LOG(gain_log) << "Steam Streaming Microphone gain "sv << current << " dB -> 0 dB"sv
                              << " (the endpoint offers up to "sv << maximum << " dB, which would clip speech)"sv;
        }
        volume->SetMute(FALSE, nullptr);
      }

      /**
       * @brief Set one endpoint's device format.
       *
       * @param device_id Endpoint to change.
       * @param format Format to set.
       * @return The HRESULT, so a refusal can be named rather than guessed at.
       */
     public:
      static HRESULT set_device_format(const std::wstring &device_id, const WAVEFORMATEXTENSIBLE &format) {
        audio::policy_t policy;
        auto status = CoCreateInstance(CLSID_CPolicyConfigClient, nullptr, CLSCTX_ALL,
                                       IID_IPolicyConfig, (void **) &policy);
        if (FAILED(status)) {
          return status;
        }
        if (!policy) {
          return E_NOINTERFACE;
        }

        // Copied before the call for the same reason set_format() copies:
        // IPolicyConfig is undocumented and has been observed to take
        // ownership of what it is handed.
        std::wstring id_copy {device_id};
        WAVEFORMATEXTENSIBLE format_copy {format};
        WAVEFORMATEXTENSIBLE mix_copy {format};
        return policy->SetDeviceFormat(id_copy.c_str(),
                                       (WAVEFORMATEX *) &format_copy,
                                       (WAVEFORMATEX *) &mix_copy);
      }

      /**
       * @brief Read one endpoint's device format, the format its pin runs.
       *
       * Deliberately not GetMixFormat. The mix format is what shared-mode
       * clients see and is always 32-bit float no matter what the pin is doing,
       * so two pins can report identical mix formats while their device formats
       * differ. Measured with the playback pin at 48 kHz stereo 32-bit and the
       * recording pin at 48 kHz stereo 16-bit: both reported a 48 kHz stereo
       * 32-bit float mix format. The driver copies raw bytes between the two,
       * so eight bytes a frame were going in and four were coming out.
       *
       * @param device_enum Enumerator to look the endpoint up with.
       * @param device_id Endpoint to read.
       * @param out Receives the format.
       * @return `true` when the property was there and was read.
       */
      static bool read_device_format(audio::device_enum_t &device_enum, const std::wstring &device_id,
                                     WAVEFORMATEXTENSIBLE &out) {
        audio::device_t device;
        if (FAILED(device_enum->GetDevice(device_id.c_str(), &device)) || !device) {
          return false;
        }
        audio::prop_t store;
        if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) {
          return false;
        }
        audio::prop_var_t value;
        if (FAILED(store->GetValue(PKEY_AudioEngine_DeviceFormat, &value.prop)) ||
            !value.prop.blob.pBlobData || value.prop.blob.cbSize < sizeof(WAVEFORMATEX)) {
          return false;
        }

        auto *format = (const WAVEFORMATEX *) value.prop.blob.pBlobData;
        std::size_t bytes = sizeof(WAVEFORMATEX) + format->cbSize;
        if (bytes > value.prop.blob.cbSize) {
          bytes = value.prop.blob.cbSize;
        }
        if (bytes > sizeof(WAVEFORMATEXTENSIBLE)) {
          bytes = sizeof(WAVEFORMATEXTENSIBLE);
        }
        out = {};
        std::memcpy(&out, format, bytes);
        return true;
      }

      /**
       * @brief Compare the parts of two formats the driver's FIFO cares about.
       *
       * Rate, channels and sample width decide how many bytes a frame is and
       * how fast frames go by, which is the whole of what has to agree across a
       * cable that copies bytes. dwChannelMask is left out on purpose: it names
       * which speaker a channel is for, and this device has no speakers.
       */
      static bool same_wire_format(const WAVEFORMATEXTENSIBLE &a, const WAVEFORMATEXTENSIBLE &b) {
        if (a.Format.nChannels != b.Format.nChannels ||
            a.Format.nSamplesPerSec != b.Format.nSamplesPerSec ||
            a.Format.wBitsPerSample != b.Format.wBitsPerSample ||
            a.Format.wFormatTag != b.Format.wFormatTag) {
          return false;
        }
        if (a.Format.wFormatTag != WAVE_FORMAT_EXTENSIBLE) {
          return true;
        }
        return a.Samples.wValidBitsPerSample == b.Samples.wValidBitsPerSample &&
               IsEqualGUID(a.SubFormat, b.SubFormat);
      }

      /**
       * @brief Describe a format for a log line.
       */
      static std::string describe_format(const WAVEFORMATEXTENSIBLE &format) {
        bool is_float = format.Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                        IsEqualGUID(format.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        return std::format("{} Hz {} ch {}-bit {}", format.Format.nSamplesPerSec,
                           format.Format.nChannels, format.Format.wBitsPerSample,
                           is_float ? "float" : "integer");
      }

      /**
       * @brief Put both pins of the virtual cable on one identical format.
       *
       * The driver bridges its render and capture pins with a raw byte FIFO and
       * converts nothing, so the only thing that makes sound come out the far
       * end is the two pins agreeing exactly. This is the one place that is
       * decided, and it is cheap enough to run again before each stream.
       *
       * @param capture_id Recording endpoint, the side applications open.
       * @param render_id Playback endpoint, the side this sink writes.
       * @param outcome Receives the format both pins ended on, or why none stuck.
       * @param changed Set when a format was actually written and the read-back
       *                confirms it landed, which invalidates every client on
       *                the endpoint.
       * @return `true` when both pins have been read back on the same format.
       */
      static bool match_pins(const std::wstring &capture_id, const std::wstring &render_id,
                             std::string &outcome, bool &changed) {
        changed = false;

        audio::device_enum_t device_enum;
        if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                    IID_IMMDeviceEnumerator, (void **) &device_enum)) || !device_enum) {
          outcome = "Windows audio device enumeration is unavailable";
          return false;
        }

        WAVEFORMATEXTENSIBLE capture_now {};
        WAVEFORMATEXTENSIBLE render_now {};
        bool read_capture = read_device_format(device_enum, capture_id, capture_now);
        bool read_render = read_device_format(device_enum, render_id, render_now);

        HRESULT capture_status = S_OK;
        HRESULT render_status = S_OK;

        for (const auto &candidate : mic_pin_formats()) {
          bool capture_matches = read_capture && same_wire_format(capture_now, candidate);
          bool render_matches = read_render && same_wire_format(render_now, candidate);

          capture_status = capture_matches ? S_OK : set_device_format(capture_id, candidate);
          render_status = render_matches ? S_OK : set_device_format(render_id, candidate);

          if (SUCCEEDED(capture_status) && SUCCEEDED(render_status)) {
            // Read both pins back rather than believing the HRESULT. This is
            // not paranoia about error codes: IPolicyConfig is undocumented,
            // and the failure this whole function exists to prevent is silent.
            // The driver copies raw bytes between its two pins, so a pin left
            // on a different rate or byte width than its partner produces
            // garbage with no error reported anywhere, by anyone. An S_OK that
            // did not take looks exactly like an S_OK that did, right up until
            // somebody listens. The read-back is what tells them apart.
            read_capture = read_device_format(device_enum, capture_id, capture_now);
            read_render = read_device_format(device_enum, render_id, render_now);
            bool capture_took = read_capture && same_wire_format(capture_now, candidate);
            bool render_took = read_render && same_wire_format(render_now, candidate);

            if (capture_took && render_took) {
              // A pin counts as changed only when it was written and the
              // read-back shows the write landed, because that is what
              // invalidates the clients on the endpoint.
              changed = (!capture_matches && capture_took) || (!render_matches && render_took);
              outcome = describe_format(candidate);
              return true;
            }

            // Accepted and ignored. Try the next candidate; capture_now and
            // render_now already hold the read-back, so the next iteration
            // judges against what the pins are actually on.
            continue;
          }

          // One pin may have taken the candidate while the other refused it,
          // which leaves them further apart than they started. Re-read before
          // judging the next candidate against stale values.
          read_capture = read_device_format(device_enum, capture_id, capture_now);
          read_render = read_device_format(device_enum, render_id, render_now);
        }

        if (SUCCEEDED(capture_status) && SUCCEEDED(render_status)) {
          // Every candidate was accepted and none of them stuck, so there is no
          // refusal to name. Printing the HRESULTs here would print two zeroes
          // and send the reader looking for a fault in the wrong place; print
          // what the pins are actually sitting on instead.
          outcome = std::format("every format was accepted and none applied; recording pin {}, playback pin {}",
                                read_capture ? describe_format(capture_now) : std::string {"unreadable"},
                                read_render ? describe_format(render_now) : std::string {"unreadable"});
        } else {
          outcome = std::format("recording pin 0x{:x}, playback pin 0x{:x}",
                                (std::uint32_t) capture_status, (std::uint32_t) render_status);
        }
        return false;
      }

      /**
       * @brief Find, open and configure the Streaming Microphone's render side.
       */
      bool open_device(audio::audio_client_t &audio_client, audio::audio_render_t &render_client,
                       HANDLE &buffer_event, UINT32 &buffer_frames, std::string &error) {
        audio::audio_control_t control;
        if (control.init()) {
          error = "Windows audio device enumeration is unavailable";
          return false;
        }

        // eRender, not eCapture. The capture side is what applications open as
        // a microphone; this is the other end of the same cable, and writing
        // here is what makes sound come out there. Looking it up by the same
        // matcher the status check uses keeps one naming scheme rather than
        // adding a second.
        auto matched = control.find_device_id(control.match_steam_microphone(), eRender);
        if (!matched) {
          device_missing = true;
          error = "The Steam Streaming Microphone is not installed. Install it under Extensions.";
          return false;
        }

        audio::device_enum_t device_enum;
        auto status = CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                       IID_IMMDeviceEnumerator, (void **) &device_enum);
        if (FAILED(status) || !device_enum) {
          error = "Windows audio device enumeration is unavailable";
          return false;
        }

        auto capture_match = control.find_device_id(control.match_steam_microphone(), eCapture);
        if (!capture_match) {
          device_missing = true;
          error = "The Steam Streaming Microphone has no recording endpoint";
          return false;
        }
        recording_id = capture_match->second;

        // Put both pins on one format before anything is activated on either.
        //
        // prepare_microphone() already did this at launch, so on an ordinary
        // machine this reads two properties, finds them equal, writes nothing
        // and returns. It runs again here because a user can change the
        // recording pin in Sound settings between launch and a stream, and a
        // pin changed behind our back is exactly the fault this whole function
        // exists to avoid.
        //
        // Nothing may be open across the endpoint while this runs.
        // SetDeviceFormat invalidates every client on it, so calling it
        // unconditionally at each open used to invalidate the client this
        // function was in the middle of building, and SetEventHandle came back
        // AUDCLNT_E_DEVICE_INVALIDATED on the second and every later stream.
        {
          std::string outcome;
          bool changed = false;
          if (!match_pins(capture_match->second, matched->second, outcome, changed)) {
            // Not fatal. The pins may still happen to agree, and a microphone
            // is never allowed to fail a stream.
            BOOST_LOG(warning) << "Steam Streaming Microphone pins would not take a shared format: "sv
                               << outcome << ". Recorded audio may play at the wrong rate."sv;
          } else if (changed) {
            BOOST_LOG(info) << "Steam Streaming Microphone pins set to "sv << outcome
                            << " at stream time; the recording pin had been changed since launch"sv;
            // The endpoint has just been invalidated; give Windows a moment to
            // republish it before anything opens it again.
            Sleep(200);
          }
        }
        set_unity_gain(capture_match->second);

        audio::device_t device;
        status = device_enum->GetDevice(matched->second.c_str(), &device);
        if (FAILED(status) || !device) {
          error = std::format("Windows would not open the Steam Streaming Microphone (0x{:x})", (std::uint32_t) status);
          return false;
        }

        status = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void **) &audio_client);
        if (FAILED(status)) {
          error = std::format("Windows would not activate the Steam Streaming Microphone (0x{:x})", (std::uint32_t) status);
          return false;
        }

        // The playback pin's own mix format, read after match_pins has settled
        // it. A shared-mode client has no say in this: the engine converts
        // whatever it is handed into the pin's device format, and the only
        // format Initialize accepts in shared mode is the mix format itself.
        // It follows the device format's rate and channel count and is always
        // 32-bit float, so mono pins give a mono float mix format here and the
        // write path has nothing to duplicate.
        audio::wave_format_t target;
        status = audio_client->GetMixFormat(&target);
        if (FAILED(status) || !target) {
          error = std::format("Could not read the Steam Streaming Microphone's playback format (0x{:x})", (std::uint32_t) status);
          return false;
        }

        out_rate = target->nSamplesPerSec;
        out_channels = target->nChannels;
        out_bits = target->wBitsPerSample;
        out_is_float = target->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                       (target->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                        IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(target.get())->SubFormat,
                                    KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
        if (!out_is_float && out_bits != 16) {
          error = std::format("The playback side is set to {}-bit integer, which this build cannot produce", out_bits);
          return false;
        }

        // Shared mode, because exclusive mode is not available here: this
        // driver answers IsFormatSupported with E_NOTIMPL and refuses to open
        // exclusively at all.
        REFERENCE_TIME duration = 200 * 10000;
        status = audio_client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                          AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                          duration, 0, target.get(), nullptr);
        if (FAILED(status)) {
          error = std::format("The playback pin would not take its own mix format, {} Hz {} ch {} bit (0x{:x})",
                              out_rate, out_channels, out_bits, (std::uint32_t) status);
          return false;
        }

        BOOST_LOG(info) << "Steam Streaming Microphone is set to "sv << out_rate << " Hz "sv
                        << out_channels << " ch "sv << out_bits << "-bit "sv
                        << (out_is_float ? "float"sv : "integer"sv) << "; matching it"sv
                        << (out_rate == (DWORD) MIC_SAMPLE_RATE ? " with no resampling"sv : " and resampling to it"sv);

        buffer_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (!buffer_event) {
          error = "Could not create the microphone render event";
          return false;
        }

        status = audio_client->SetEventHandle(buffer_event);
        if (FAILED(status)) {
          error = std::format("Could not arm the microphone render event (0x{:x})", (std::uint32_t) status);
          return false;
        }

        status = audio_client->GetBufferSize(&buffer_frames);
        if (FAILED(status)) {
          error = std::format("Could not read the microphone render buffer size (0x{:x})", (std::uint32_t) status);
          return false;
        }

        status = audio_client->GetService(IID_IAudioRenderClient, (void **) &render_client);
        if (FAILED(status)) {
          error = std::format("Could not get the microphone render client (0x{:x})", (std::uint32_t) status);
          return false;
        }

        return true;
      }

      /**
       * @brief Resample one decoded packet to the capture pin's rate.
       *
       * Linear interpolation with the phase and last sample carried across
       * packets, so consecutive packets join without a step. Only runs when the
       * capture pin is set to something other than 48 kHz; at 48 kHz the packet
       * is used as-is and this costs nothing.
       *
       * @param samples Decoded mono samples at MIC_SAMPLE_RATE.
       * @param frames How many.
       * @return Frames written into `resampled`.
       */
      UINT32 resample(const float *samples, UINT32 frames) {
        double step = (double) MIC_SAMPLE_RATE / (double) out_rate;
        resampled.clear();
        resampled.reserve((std::size_t) (frames / step) + 2);

        while (resample_pos < frames) {
          auto index = (long) resample_pos;
          double frac = resample_pos - (double) index;
          float a = index == 0 ? resample_prev : samples[index - 1];
          float b = samples[index];
          resampled.push_back(a + (float) frac * (b - a));
          resample_pos += step;
        }

        resample_prev = samples[frames - 1];
        resample_pos -= frames;
        return (UINT32) resampled.size();
      }

      /**
       * @brief Frames as whole milliseconds at the pin's rate, for log lines.
       */
      long frames_to_ms(std::uint64_t frames) const {
        return out_rate ? (long) (frames * 1000 / out_rate) : 0;
      }

      /**
       * @brief Push silence into the render buffer until it holds `want`.
       *
       * Allocation free, and it never memsets: AUDCLNT_BUFFERFLAGS_SILENT tells
       * the engine to treat the block as zeroes without anybody writing them.
       *
       * @param render_client Render client to write through.
       * @param buffer_frames Size of the whole render buffer.
       * @param padding What the buffer already holds.
       * @param want Depth to reach.
       * @return The depth actually reached.
       */
      UINT32 prime_silence(audio::audio_render_t &render_client, UINT32 buffer_frames,
                           UINT32 padding, UINT32 want) {
        if (padding >= want) {
          return padding;
        }
        UINT32 room = buffer_frames > padding ? buffer_frames - padding : 0;
        UINT32 need = std::min(want - padding, room);
        if (need == 0) {
          return padding;
        }
        BYTE *buffer = nullptr;
        if (FAILED(render_client->GetBuffer(need, &buffer)) || !buffer) {
          return padding;
        }
        render_client->ReleaseBuffer(need, AUDCLNT_BUFFERFLAGS_SILENT);
        silence_frames += need;
        return padding + need;
      }

      /**
       * @brief Decide what this packet does to the buffer's depth.
       *
       * The whole of the drift and jitter correction, and the mirror image of
       * ``AudioEngineRenderer.RenderState`` on the playback side. The shape is
       * the same and so is the reasoning; only the direction is reversed,
       * because there Serval is the consumer pulling from a ring and here
       * Caracal is the producer pushing into the render buffer. The quantity
       * being controlled is the same either way: how much audio is sitting in
       * front of the consumer.
       *
       * GetCurrentPadding is that quantity. It is what the engine has been
       * handed and has not played yet, so it is both the safety margin against
       * the next late packet and, one for one, the standing latency between the
       * client speaking and Windows hearing it.
       *
       * The one thing padding is not is a reading of how much audio is standing
       * in front of the engine on average. The client does not send one packet
       * every 20 ms. Its capture tap hands the encode thread 4096 frames at a
       * time, 85 ms at 48 kHz, and the encode thread turns that into four or
       * five 20 ms packets back to back with nothing pacing them, so the render
       * buffer's depth is a sawtooth that climbs 85 ms while a burst lands and
       * falls 85 ms waiting for the next one. Four of every five padding reads
       * are taken part way up the climb. That is why a run whose depth really
       * bottomed out near zero eleven times reported a 119 ms mean.
       *
       * So the sawtooth is measured and taken out. `depth_floor()` is the lowest
       * padding seen over the last half to one second, which is the bottom of
       * the sawtooth and the only depth a starvation cares about, and
       * `burst_packets()` is how many packets the client lands at once, which is
       * how much the sawtooth adds on top and therefore how much of the render
       * buffer has to stay empty.
       *
       * Six things happen here:
       *
       *  - The buffer read empty. The engine has already played silence, the
       *    cushion in force was not enough for this link, so grow it by a
       *    packet and rebuild it in one go rather than letting the next few
       *    packets each arrive into an empty buffer. The rebuild counts the
       *    packets already queued behind this one: they are part of the same
       *    burst and will be in the buffer a fraction of a millisecond from now,
       *    so only the difference needs to be silence.
       *  - The cushion is clamped to what the measured burst leaves room for.
       *    Half the render buffer, the old ceiling, is 100 ms here, and the
       *    burst adds its own 100 ms on top of whatever the cushion holds, which
       *    is exactly the 199 ms peak measured against a 200 ms buffer.
       *  - The buffer has stayed at or above the cushion for a minute. Give a
       *    half packet back, so a link that misbehaved once during a bad minute
       *    is not still paying for it at the end of the stream.
       *  - The floor has fallen below the cushion but has not hit zero. Push
       *    silence in to bring it back, but only on a quiet packet, so the
       *    make-up silence lands between words. Waiting for a zero read means
       *    waiting for an audible dropout first.
       *  - The floor is a half packet above the cushion. Shed the excess spread
       *    over a second, capped per packet at 2 percent of it so the splice
       *    stays under one pitch period, and act on every packet rather than
       *    only the quiet ones.
       *  - There is not room for the whole packet. Squeeze up to 2.5 ms out of
       *    it and let the write loop wait for the rest, and only discard it
       *    whole when the buffer is completely full and nothing at all fits.
       *
       * @param packet_peak Loudest sample in this packet, measured pre-limiter.
       * @return Frames to write, zero to drop this packet entirely. A count
       *         below `frames` means shorten the packet by the difference.
       */
      UINT32 pace(audio::audio_client_t &audio_client, audio::audio_render_t &render_client,
                  UINT32 buffer_frames, UINT32 frames, float packet_peak) {
        UINT32 padding = 0;
        if (FAILED(audio_client->GetCurrentPadding(&padding))) {
          return frames;
        }

        depth_sum += padding;
        ++depth_samples;
        if (padding > depth_peak) {
          depth_peak = padding;
        }
        note_window(padding);
        UINT32 floor = depth_floor();

        auto now = std::chrono::steady_clock::now();
        bool client_was_sending = last_packet.time_since_epoch().count() != 0 &&
                                  now - last_packet < std::chrono::milliseconds(MIC_IDLE_GAP_MS);
        last_packet = now;

        // What the burst leaves room for. Recomputed every packet because the
        // burst is a measurement, not a constant: a client whose capture tap is
        // 4096 frames lands five packets at once, one whose tap is 480 frames
        // lands one, and the cushion those two can afford is not the same.
        UINT32 limit = cushion_limit(buffer_frames, frames);
        if (cushion_frames > limit) {
          cushion_frames = limit;
        }

        if (padding == 0) {
          primed = false;
          clean_writes = 0;
          if (client_was_sending) {
            // A real starvation: packets were flowing and the buffer still ran
            // out from under the engine.
            ++starvations;
            cushion_frames = std::min(limit, cushion_frames + cushion_growth_frames);
          } else {
            // The client stopped sending. An empty buffer is the correct answer
            // to no audio, and holding it against the link would walk the
            // cushion to the ceiling every time somebody mutes their mic.
            ++idle_reprimes;
          }
        }

        if (!primed) {
          padding = prime_silence(render_client, buffer_frames, padding, prime_target(frames));
          primed = true;
          return frames;
        }

        // The floor, not this packet's padding. "The buffer stayed above the
        // cushion" has to mean the bottom of the sawtooth stayed above it; the
        // top of an arrival burst is above the cushion even on a link that runs
        // the engine dry between bursts, so counting those as clean writes gave
        // the cushion back to a link that had not earned it.
        if (floor >= cushion_frames) {
          note_clean_write();
        }

        // The mirror of the trim below, and the only thing here that adds
        // latency while audio is still playing. Three mechanisms take latency
        // out; before this, the one that put it back needed a padding read of
        // exactly zero, so the cushion was never maintained, only rebuilt after
        // the engine had already run dry and played silence mid-word. Top it
        // up on a quiet packet instead, so the make-up silence lands in a gap
        // between words. Same trade the quiet-packet drop makes, one direction
        // over. The margin is the trim's, so a depth that is one trim away from
        // the cushion is left alone rather than being topped up and trimmed
        // back down.
        //
        // Gated on the floor rather than on this one padding read, because a
        // read taken between two bursts is below the cushion every single time
        // and topping up there would inject silence in front of audio that is
        // already on its way.
        if (floor + frames + trim_margin_frames < cushion_frames && packet_peak < MIC_QUIET_PEAK) {
          padding = prime_silence(render_client, buffer_frames, padding, prime_target(frames));
          ++silence_topups;
        }

        // No room for the whole packet.
        //
        // Dropping it whole is a 20 ms hole at a packet boundary, and 52 of
        // those over 105 seconds is what the microphone cutting out sounded
        // like. The write loop does not actually need the room now: it waits on
        // the render event for whatever it cannot place immediately, and that
        // wait is bounded by how long the engine takes to free the overflow,
        // under 20 ms. So squeeze what can be squeezed inaudibly, hand the rest
        // to the write loop, and keep the drop only for a buffer with literally
        // no room at all, where waiting would be unbounded.
        if (padding + frames > buffer_frames) {
          if (padding >= buffer_frames) {
            ++dropped_late;
            return 0;
          }
          UINT32 overflow = padding + frames - buffer_frames;
          UINT32 squeeze = std::min(overflow, squeeze_cap(frames));
          if (squeeze > 0) {
            squeezed_frames += squeeze;
            return frames - squeeze;
          }
          return frames;
        }

        // Everything below is about standing latency, so it reads the floor.
        // The instantaneous padding is four fifths sawtooth and trimming on it
        // would shave the top of every burst while the trough stayed where it
        // was.
        UINT32 excess = floor > cushion_frames ? floor - cushion_frames : 0;
        if (excess < trim_margin_frames) {
          return frames;
        }
        if (excess >= drop_margin_frames && packet_peak < MIC_QUIET_PEAK) {
          ++dropped_quiet;
          return 0;
        }
        UINT32 trim = std::min((UINT32) (excess / MIC_TRIM_PACKETS), trim_cap(frames));
        if (trim == 0 || frames <= trim) {
          return frames;
        }
        trimmed_frames += trim;
        return frames - trim;
      }

      /**
       * @brief The deepest cushion the measured arrival burst leaves room for.
       *
       * The cushion is the bottom of the sawtooth and the burst is its height,
       * so the render buffer has to hold both plus the slack the trim is allowed
       * to sit on before it acts. Half the buffer, which is what the ceiling used
       * to be on its own, does not: 100 ms of cushion plus a five-packet burst is
       * 200 ms against a 200 ms buffer, and every packet past that point hit the
       * hard drop.
       *
       * @param buffer_frames Size of the whole render buffer.
       * @param frames Frames in the packet being placed, which is the unit the
       *        burst is counted in.
       */
      UINT32 cushion_limit(UINT32 buffer_frames, UINT32 frames) const {
        auto burst = (std::uint64_t) (burst_packets() + 1) * frames;
        auto reserve = burst + trim_margin_frames;
        UINT32 room = (std::uint64_t) buffer_frames > reserve ? buffer_frames - (UINT32) reserve : 0;
        return std::max(cushion_floor_frames, std::min(cushion_ceiling_frames, room));
      }

      /**
       * @brief The depth to prime silence to, given what is already queued.
       *
       * The reason 11 starvations turned into 1200 ms of inserted silence. A
       * starvation is read at the first packet of a burst, which is the one
       * moment the buffer is empty, and at that moment the other four packets of
       * the same burst are already sitting in this object's queue microseconds
       * away from being written. Priming a whole cushion of silence there puts
       * 100 ms in and then lands 80 ms of real audio on top of it, so the depth
       * comes out of a starvation at 180 ms in a 200 ms buffer. Counting the
       * queue makes the insert only the part that will still be missing. Frames
       * the packet in hand still brings after a loss count the same way.
       */
      UINT32 prime_target(UINT32 frames) const {
        auto pending = (std::uint64_t) (std::min(queued_packets, MIC_QUEUE_DEPTH) + following_frames) * frames;
        return (std::uint64_t) cushion_frames > pending ? cushion_frames - (UINT32) pending : 0;
      }

      /**
       * @brief Frames one packet may be shortened by while staying inaudible.
       */
      UINT32 trim_cap(UINT32 frames) const {
        return (UINT32) ((std::uint64_t) frames * MIC_TRIM_MAX_PERMILLE / 1000);
      }

      /**
       * @brief Frames one packet may be shortened by to make it fit.
       */
      UINT32 squeeze_cap(UINT32 frames) const {
        return (UINT32) ((std::uint64_t) frames * MIC_SQUEEZE_MAX_PERMILLE / 1000);
      }

      /**
       * @brief Fold this packet's padding and queue depth into the window.
       *
       * A hopping minimum and maximum: one window is being filled while the
       * previous complete one is still being read, so the estimate always covers
       * at least MIC_DEPTH_WINDOW_PACKETS packets and never more than twice
       * that. Two comparisons and a counter, no history buffer, nothing to
       * allocate, which is what it has to be on a per-packet path.
       */
      void note_window(UINT32 padding) {
        if (padding < depth_floor_current) {
          depth_floor_current = padding;
        }
        if (queued_packets > burst_peak_current) {
          burst_peak_current = queued_packets;
        }
        if (++depth_window_packets < MIC_DEPTH_WINDOW_PACKETS) {
          return;
        }
        depth_floor_previous = depth_floor_current;
        burst_peak_previous = burst_peak_current;
        depth_floor_current = DEPTH_UNSET;
        burst_peak_current = 0;
        depth_window_packets = 0;
      }

      /**
       * @brief Lowest padding seen over the last half to one second.
       *
       * The bottom of the arrival sawtooth, which is the depth that decides
       * whether the engine runs dry, and the depth the standing latency really
       * is. After a starvation this reads zero for up to a second, which stops
       * the trim shedding audio out of a buffer that has just been refilled.
       */
      UINT32 depth_floor() const {
        UINT32 floor = std::min(depth_floor_current, depth_floor_previous);
        // Only before the first padding read, which report() can reach if the
        // first packets all fail to decode. Zero rather than the sentinel, so
        // the log line reads 0 ms instead of 89478 and the trim stays quiet.
        return floor == DEPTH_UNSET ? 0 : floor;
      }

      /**
       * @brief Packets the client lands at once, past the first.
       */
      std::size_t burst_packets() const {
        return std::max(burst_peak_current, burst_peak_previous);
      }

      /**
       * @brief Count a write that found the buffer healthy, and decay the
       *        cushion once enough of them have piled up.
       */
      void note_clean_write() {
        if (cushion_frames <= cushion_floor_frames) {
          return;
        }
        ++clean_writes;
        if (clean_writes < MIC_CUSHION_DECAY_PACKETS) {
          return;
        }
        clean_writes = 0;
        cushion_frames = cushion_frames > cushion_floor_frames + cushion_decay_frames ?
                           cushion_frames - cushion_decay_frames :
                           cushion_floor_frames;
      }

      /**
       * @brief Shorten a packet in place by `trim` frames without leaving a step
       *        in the waveform.
       *
       * Truncating the tail is what the old one-frame trim did, and one frame is
       * short enough to get away with: a 200 Hz waveform moves 2.6 degrees in
       * that time, so the step at the join is a few per cent of full scale. 19
       * frames is 28 degrees, and the step can reach half of full scale, which
       * is a click, fifty times a second.
       *
       * So the removed frames are crossfaded away instead. The last `trim`
       * frames that survive are blended from where they are toward where they
       * would have been `trim` frames later, so the packet still ends on the
       * sample the next packet has to join, and what happened in between is a
       * 2 percent time compression rather than a cut. It is overlap-add with the
       * pitch-period search left out, which is affordable because the overlap is
       * 0.4 ms and no voice has a period that short.
       *
       * `trim` multiply-adds on a buffer that is already in cache, no branches
       * in the loop, nothing allocated.
       *
       * @return Frames now in `samples`, always `frames - trim`.
       */
      static UINT32 blend_trim(float *samples, UINT32 frames, UINT32 trim) {
        if (trim == 0 || trim >= frames) {
          return frames;
        }
        if (2 * trim <= frames) {
          UINT32 start = frames - 2 * trim;
          for (UINT32 i = 0; i < trim; ++i) {
            float weight = (float) (i + 1) / (float) (trim + 1);
            samples[start + i] = samples[start + i] * (1.0f - weight) + samples[start + trim + i] * weight;
          }
        }
        return frames - trim;
      }

      /**
       * @brief Copy one decoded packet into the device, waiting for room.
       *
       * There is no resampling and no channel duplication here in the ordinary
       * case, on purpose: the client encodes at 48 kHz mono, Opus decodes at
       * 48 kHz mono, and match_pins() puts both pins at 48 kHz mono. The
       * resampler and the channel loop are what happens when that could not be
       * arranged.
       */
      void write_frames(audio::audio_client_t &audio_client, audio::audio_render_t &render_client,
                        HANDLE buffer_event, UINT32 buffer_frames,
                        float *samples, UINT32 frames, float packet_peak) {
        // One conversion, done once per packet, on this thread. The client
        // always sends 48 kHz mono; everything the capture pin might be set to
        // is absorbed here rather than on the Mac.
        float *source = samples;
        if (out_rate != (DWORD) MIC_SAMPLE_RATE) {
          frames = resample(samples, frames);
          source = resampled.data();
        }
        if (frames == 0) {
          return;
        }

        UINT32 keep = pace(audio_client, render_client, buffer_frames, frames, packet_peak);
        if (keep == 0) {
          return;
        }
        if (keep < frames) {
          frames = blend_trim(source, frames, frames - keep);
        }

        UINT32 written = 0;

        while (written < frames) {
          UINT32 padding = 0;
          auto status = audio_client->GetCurrentPadding(&padding);
          if (FAILED(status)) {
            note_write_failure(status);
            return;
          }

          UINT32 room = buffer_frames > padding ? buffer_frames - padding : 0;
          if (room == 0) {
            if (WaitForSingleObject(buffer_event, 100) != WAIT_OBJECT_0) {
              ++write_stalls;
              return;
            }
            continue;
          }

          UINT32 chunk = std::min(room, frames - written);
          BYTE *buffer = nullptr;
          status = render_client->GetBuffer(chunk, &buffer);
          if (FAILED(status) || !buffer) {
            note_write_failure(status);
            return;
          }

          for (UINT32 frame = 0; frame < chunk; ++frame) {
            float sample = source[written + frame];
            for (WORD channel = 0; channel < out_channels; ++channel) {
              auto slot = (std::size_t) frame * out_channels + channel;
              if (out_is_float) {
                reinterpret_cast<float *>(buffer)[slot] = sample;
              } else {
                auto clamped = sample < -1.0f ? -1.0f : (sample > 1.0f ? 1.0f : sample);
                reinterpret_cast<std::int16_t *>(buffer)[slot] = (std::int16_t) (clamped * 32767.0f);
              }
            }
          }
          status = render_client->ReleaseBuffer(chunk, 0);
          if (FAILED(status)) {
            note_write_failure(status);
            return;
          }
          written += chunk;
          frames_written += chunk;
        }
      }

      /**
       * @brief Warn when playback problems grow, at most once per MIC_WARNING_INTERVAL.
       *
       * Counts decode failures, write failures, starvations and late drops since
       * the previous warning, or since the sink started for the first one.
       */
      void warn_about_new_problems() {
        if (decode_failed == warned_decode_failed && write_failed == warned_write_failed &&
            starvations == warned_starvations && dropped_late == warned_dropped_late) {
          return;
        }
        auto now = std::chrono::steady_clock::now();
        if (last_warning.time_since_epoch().count() != 0 && now - last_warning < MIC_WARNING_INTERVAL) {
          return;
        }

        BOOST_LOG(warning) << "Client microphone: "sv
                           << decode_failed - warned_decode_failed << " decode failures (last "sv << last_decode_error << "), "sv
                           << write_failed - warned_write_failed << " write failures (last 0x"sv
                           << util::hex(last_write_error).to_string_view() << "), "sv
                           << starvations - warned_starvations << " starvations, "sv
                           << dropped_late - warned_dropped_late << " late packets dropped in the last "sv
                           << std::chrono::duration_cast<std::chrono::seconds>(now - warning_window_start).count() << " s"sv;

        last_warning = now;
        warning_window_start = now;
        warned_decode_failed = decode_failed;
        warned_write_failed = write_failed;
        warned_starvations = starvations;
        warned_dropped_late = dropped_late;
      }

      /**
       * @brief Warn about new problems, and log the sink's counters at debug every 250 packets.
       *
       * The network side already reports what reached this object. These say
       * what happened to it afterwards, which is the half that was silent when
       * every packet arrived and nothing came out.
       */
      void report() {
        warn_about_new_problems();
        if (dequeued == 0 || dequeued % 250 != 0) {
          return;
        }
        auto now = std::chrono::steady_clock::now();
        if (first_write.time_since_epoch().count() == 0) {
          first_write = now;
        }
        // Frames actually played per second of wall clock. The client sends
        // 48000 a second; a materially different number here is the whole
        // explanation for audio that plays too slow or too fast, and it cannot
        // be seen from packet counts alone.
        // Instantaneous, measured between reports. A cumulative average
        // anchored at the first report counts frames written before it and
        // reads high for minutes, which is exactly how this line first
        // suggested a playback-speed fault that was not there.
        double rate = 0;
        if (last_report.time_since_epoch().count() != 0) {
          auto since = std::chrono::duration<double>(now - last_report).count();
          if (since > 0.1) {
            rate = (double) (frames_written - last_frames_written) / since;
          }
        }
        last_report = now;
        last_frames_written = frames_written;
        const auto &loss = decoder.loss();
        double rms = signal_samples ? std::sqrt(signal_energy / (double) signal_samples) : 0;
        // Mean depth over the whole stream so far, not since the last report:
        // the cushion moves on the scale of minutes and the mean is what says
        // where it settled. The peak is what says how bad the worst burst was.
        long mean_depth = depth_samples ? frames_to_ms(depth_sum / depth_samples) : 0;

        BOOST_LOG(debug) << "Client microphone sink: "sv << dequeued << " packets, "sv
                         << frames_written << " frames written, "sv
                         << loss.recovered << " lost packets recovered + "sv << loss.concealed << " concealed, "sv
                         << loss.late << " duplicate or out-of-order packets ignored, "sv
                         << decode_failed << " decode failures (last "sv << last_decode_error << "), "sv
                         << write_failed << " write failures (last 0x"sv
                         << util::hex(last_write_error).to_string_view() << "), "sv
                         << write_stalls << " stalls | signal peak "sv << signal_peak
                         << " rms "sv << rms << " | playing "sv << (long) rate
                         << " frames/sec (client sends "sv << MIC_SAMPLE_RATE << "), "sv
                         << limited_samples << " samples limited"sv
                         << " | depth "sv << mean_depth << " ms mean, "sv
                         << frames_to_ms(depth_peak) << " ms peak, cushion "sv
                         << frames_to_ms(cushion_frames) << " ms, "sv
                         << starvations << " starvations, "sv
                         << idle_reprimes << " idle re-primes, "sv
                         << frames_to_ms(silence_frames) << " ms silence inserted, "sv
                         << silence_topups << " quiet top-ups, "sv
                         << trimmed_frames << " frames trimmed, "sv
                         << dropped_quiet << " quiet + "sv << dropped_late
                         << " late packets dropped, queue "sv << queued_packets
                         << " deep ("sv << queued_peak << " peak)"sv
                         // The three that say where the depth really sits. `mean`
                         // above is taken over every padding read, four fifths of
                         // which land part way up an arrival burst, so it reads
                         // high by roughly half the burst. `floor` is the bottom
                         // of the sawtooth over the last half second, which is
                         // the number that decides whether the engine runs dry
                         // and the number the standing latency actually is, and
                         // `burst` is how much the client lands at once, which is
                         // how much of the render buffer cannot be used.
                         << " | floor "sv << frames_to_ms(depth_floor()) << " ms, burst "sv
                         << (burst_packets() + 1) << " packets, "sv
                         << squeezed_frames << " frames squeezed"sv;
      }

      // What the playback pin is set to, read at open and matched exactly.
      // The client always sends the same cheap thing; everything variable is
      // absorbed here.
      DWORD out_rate = MIC_SAMPLE_RATE;
      WORD out_channels = 2;
      WORD out_bits = 32;
      bool out_is_float = true;

      // Depth control. All of it is touched only by the worker thread, between
      // the moment open_device() returns and the moment the thread exits, so
      // none of it needs a lock and none of it allocates. Sizes are in output
      // frames because that is what GetCurrentPadding speaks; the constants
      // they come from are in milliseconds because that is what the reasoning
      // is in. Set in run() once out_rate and buffer_frames are known.
      UINT32 cushion_frames = 0;  ///< Depth being aimed for right now.
      UINT32 cushion_floor_frames = 0;  ///< PREROLL_MS, and the shallowest it goes back to.
      UINT32 cushion_ceiling_frames = 0;  ///< Half the render buffer.
      UINT32 cushion_growth_frames = 0;  ///< Added on a starvation.
      UINT32 cushion_decay_frames = 0;  ///< Given back after a clean minute.
      UINT32 trim_margin_frames = 0;  ///< Excess above which a frame a packet is shed.
      UINT32 drop_margin_frames = 0;  ///< Excess above which a quiet packet is dropped whole.
      bool primed = false;  ///< False while the cushion is being rebuilt.
      std::uint64_t clean_writes = 0;  ///< Consecutive writes that found the buffer at or above the cushion.
      std::chrono::steady_clock::time_point last_packet {};

      // The sawtooth measurement. A hopping window: `_current` is being filled,
      // `_previous` is the last complete one, and the estimate reads both, so it
      // always covers between one and two windows without keeping a history.
      static constexpr UINT32 DEPTH_UNSET = 0xFFFFFFFFu;
      UINT32 depth_floor_current = DEPTH_UNSET;
      UINT32 depth_floor_previous = DEPTH_UNSET;
      std::size_t burst_peak_current = 0;
      std::size_t burst_peak_previous = 0;
      std::uint64_t depth_window_packets = 0;

      // What the depth control did, for the report line. Without these the only
      // way to know whether any of it fired is to listen.
      std::uint64_t depth_sum = 0;
      std::uint64_t depth_samples = 0;
      UINT32 depth_peak = 0;
      std::uint64_t starvations = 0;
      std::uint64_t idle_reprimes = 0;
      std::uint64_t silence_frames = 0;
      std::uint64_t silence_topups = 0;
      std::uint64_t trimmed_frames = 0;
      std::uint64_t squeezed_frames = 0;
      std::uint64_t dropped_quiet = 0;
      std::uint64_t dropped_late = 0;
      std::size_t queued_packets = 0;
      std::size_t queued_peak = 0;
      std::size_t following_frames = 0;  ///< Frames still to come from the packet being decoded.

      // Linear resampler state, carried across packets so the seam between two
      // does not click fifty times a second. Unused when the capture pin is
      // already at 48 kHz, which is the common case.
      double resample_pos = 0;
      float resample_prev = 0;
      std::vector<float> resampled;

      mic_decoder_t decoder;  ///< Touched only by the worker thread.

      // Touched only by the worker thread, so plain counters rather than
      // atomics: the thread that increments them is the thread that prints them.
      std::uint64_t dequeued = 0;
      // Signal measurement, so input and output can be compared end to end.
      float signal_peak = 0;
      double signal_energy = 0;
      std::uint64_t signal_samples = 0;
      std::uint64_t limited_samples = 0;
      std::uint64_t last_frames_written = 0;
      std::chrono::steady_clock::time_point last_report {};
      std::chrono::steady_clock::time_point first_write {};
      std::uint64_t frames_written = 0;
      std::uint64_t decode_failed = 0;
      std::uint64_t write_failed = 0;
      std::uint64_t write_stalls = 0;
      int last_decode_error = 0;
      HRESULT last_write_error = S_OK;
      std::uint64_t opens = 0;  ///< Times the device started playing.
      HRESULT lost_status = S_OK;  ///< The failure that means the open device is dead.
      bool device_missing = false;  ///< The last open found no device at all.
      std::wstring recording_id;  ///< Endpoint applications record the client from.

      // Counter values at the last problem warning, and when it was logged.
      std::uint64_t warned_decode_failed = 0;
      std::uint64_t warned_write_failed = 0;
      std::uint64_t warned_starvations = 0;
      std::uint64_t warned_dropped_late = 0;
      std::chrono::steady_clock::time_point last_warning {};
      std::chrono::steady_clock::time_point warning_window_start {};

      std::thread worker;
      std::mutex mutex;
      std::condition_variable wake;
      mic_queue_t queue {MIC_QUEUE_DEPTH};
      std::size_t dropped = 0;
      std::uint64_t discarded = 0;  ///< Packets that arrived while no device was open.
      bool stopping = false;
      bool playing = false;  ///< The device is open and started, so packets are worth queueing.
    };

  }  // namespace

  void prepare_microphone() {
    audio::co_init_t co;
    audio::audio_control_t control;
    if (control.init()) {
      return;
    }

    auto capture = control.find_device_id(control.match_steam_microphone(), eCapture);
    auto render = control.find_device_id(control.match_steam_microphone(), eRender);
    if (!capture || !render) {
      return;
    }

    std::string outcome;
    bool changed = false;
    bool matched = wasapi_mic_sink_t::match_pins(capture->second, render->second, outcome, changed);
    wasapi_mic_sink_t::set_unity_gain(capture->second);

    if (matched) {
      BOOST_LOG(info) << "Steam Streaming Microphone pins "sv
                      << (changed ? "set to "sv : "already at "sv) << outcome;
    } else {
      // Never fatal, and never silent. The stream still opens; it just may play
      // back at the wrong rate, and this line is what says so.
      BOOST_LOG(warning) << "Steam Streaming Microphone pins would not take a shared format ("sv
                         << outcome << "). Set the same Default Format on both halves of the device"sv
                         << " in Sound settings, or recorded audio will play at the wrong rate."sv;
    }
  }

  void restore_recording_default() {
    recording_default_record_t record;
    const auto loan = record.load();
    if (!loan || loan->applied.empty()) {
      return;
    }

    audio::co_init_t co;
    audio::audio_control_t control;
    if (control.init()) {
      return;
    }

    // Right after Windows starts, a USB microphone may not be there yet. It stays in the
    // record for the next stream or start then.
    audio::endpoint_roles_t roles {control.policy, control.device_enum, eCapture};
    if (audio::settle_roles(roles, *loan, record).count) {
      BOOST_LOG(info) << "Restored the default recording device left over from an earlier stream"sv;
    }
  }

  std::unique_ptr<mic_sink_t> open_microphone_sink(std::string &error) {
    auto sink = std::make_unique<wasapi_mic_sink_t>();
    if (!sink->start(error)) {
      return nullptr;
    }
    return sink;
  }

  install_result_t install(device_e device) {
    install_result_t result {};

    const auto &driver = driver_of(device);
    auto steam_dir = std::filesystem::path {expanded_driver_dir()};
    auto inf_path = steam_dir / driver.inf;

    // Steam's copy wins whenever it is on disk. It is the copy Windows already
    // trusts on a machine that has had Steam, and replacing it would mean two
    // versions of one driver identity on the same machine. Caracal's copy is
    // for the machines that never had Steam, and for the half of a Steam
    // install that was never created.
    std::error_code ec;
    if (!std::filesystem::exists(inf_path, ec)) {
      auto packaged_dir = packaged_driver_dir();
      if (!std::filesystem::exists(packaged_dir / driver.inf, ec)) {
        result.no_source = true;
        result.error = no_source_reason(driver, steam_dir, packaged_dir);
        return result;
      }

      if (!stage_packaged_driver(driver, packaged_dir, steam_dir, result.error)) {
        return result;
      }
    }

    audio::co_init_t co;
    audio::audio_control_t control;
    if (control.init()) {
      result.error = "Windows audio device enumeration is unavailable";
      return result;
    }

    result.ok = control.install_steam_audio_driver(driver, inf_path.wstring(), result.error);
    return result;
  }

#else

  status_t status() {
    status_t result {};
    result.error = "Steam streaming audio drivers are only packaged for x64 Windows";
    return result;
  }

  install_result_t install(device_e) {
    install_result_t result {};
    result.no_source = true;
    result.error = "Steam streaming audio drivers are only packaged for x64 Windows";
    return result;
  }

#endif

}  // namespace platf::steam_audio
