/**
 * @file src/platform/windows/steam_audio.h
 * @brief The Steam streaming audio devices: status and install outside audio_control_t.
 *
 * There are two virtual audio drivers here: the Streaming Speakers sink, which
 * Caracal uses to capture host audio, and the Streaming Microphone source,
 * which client-to-host mic passthrough will use. They ship in one folder, but
 * they are two devices with two .inf files, and having one without the other is
 * the ordinary case rather than the odd one: Steam creates the speakers the
 * first time it streams and never creates the microphone unless asked, and
 * removing Steam leaves both devices behind. So they are reported one at a time
 * and installed one at a time. Treating them as a single unit reported a
 * machine with working speakers as having nothing at all.
 *
 * Steam's copy of a driver wins whenever it is on disk. When it is not, Caracal
 * stages its own copy into the folder Steam would have used and installs from
 * there, so a machine that never had Steam can still get the devices and there
 * is still only one folder to read.
 *
 * The COM machinery (MMDeviceEnumerator, IPolicyConfig) stays inside
 * audio.cpp; these entry points initialize COM for the calling thread
 * themselves, so they work from the host process or a bare subcommand.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <string>

namespace platf::steam_audio {

  /**
   * @brief Which of the two streaming audio devices is meant.
   */
  enum class device_e {
    speakers,  ///< Steam Streaming Speakers, the render endpoint Caracal captures.
    microphone,  ///< Steam Streaming Microphone, the capture endpoint mic passthrough uses.
  };

  /**
   * @brief One device: whether Windows has it, and whether it could be installed.
   */
  struct device_status_t {
    bool present;  ///< The endpoint is active in Windows right now.
    bool source_present;  ///< There is a .inf to install from, Steam's or Caracal's.
    std::string blocked;  ///< Why it cannot be installed; empty whenever source_present.
  };

  /**
   * @brief Both streaming audio devices, reported independently.
   */
  struct status_t {
    device_status_t speakers;  ///< The render endpoint.
    device_status_t microphone;  ///< The capture endpoint.
    std::string driver_dir;  ///< Steam's driver folder, where both are installed from.
    std::string packaged_dir;  ///< Caracal's own copies, used when Steam's are gone.
    std::string error;  ///< Set when the audio endpoints could not be enumerated.
  };

  /**
   * @brief Pick one device out of a status.
   *
   * @param status Status to read.
   * @param device Device to pick.
   * @return That device's entry.
   */
  const device_status_t &device_of(const status_t &status, device_e device);

  /**
   * @brief Report both streaming audio devices and whether either can be installed.
   *
   * Read-only: never installs anything, unlike the old auto-install path.
   *
   * @return Status of both devices.
   */
  status_t status();

  /**
   * @brief Result of a Steam audio install request.
   */
  struct install_result_t {
    bool ok;  ///< The device is installed.
    bool no_source;  ///< Nothing ran: no .inf on disk, Steam's or Caracal's.
    std::string error;  ///< Plain-English reason when not ok.
  };

  /**
   * @brief Install one streaming audio device, leaving the other alone.
   *
   * Installs from Steam's copy of the .inf when it is there, and from Caracal's
   * packaged copy, staged into Steam's folder, when it is not. Creates the
   * root-enumerated device the driver binds to if Windows has none, because
   * nothing else ever will. Needs administrator rights.
   *
   * @param device Which device to install.
   * @return Result with the reason on failure.
   */
  install_result_t install(device_e device);

  /**
   * @brief Plays client microphone audio into the Steam Streaming Microphone.
   *
   * The Streaming Microphone is an ordinary virtual cable: it exposes a capture
   * endpoint that applications open as a microphone, and a render endpoint
   * paired with it. Anything written into the render side comes out of the
   * capture side. This is the render side.
   *
   * Opus packets go in, because that is what arrives from the client, and the
   * decode happens on this object's own thread rather than on the network
   * thread that received them.
   */
  class mic_sink_t {
  public:
    virtual ~mic_sink_t() = default;

    /**
     * @brief Hand over one Opus packet.
     *
     * Safe to call from any thread and never blocks: the packet is copied onto
     * a bounded queue and the caller returns. A queue that is already full
     * drops the oldest packet, because a microphone that is behind is worse
     * than one that skipped, and the alternative is stalling the socket
     * thread that also serves video. Packets are discarded while the device
     * isn't open.
     *
     * @param sequence The client's packet number, which shows what was lost or came late.
     * @param opus Encoded packet.
     * @param length Packet length in bytes.
     * @return `true` when the packet was queued for playback.
     */
    virtual bool submit(std::uint32_t sequence, const std::uint8_t *opus, std::size_t length) = 0;

    /**
     * @brief Stop playing and return the session's playback totals.
     *
     * Waits for the render thread to exit. Packets submitted afterwards are ignored.
     *
     * @return One line of totals for the session summary.
     */
    virtual std::string stop() = 0;
  };

  /**
   * @brief Start playing into the Streaming Microphone's render endpoint.
   *
   * Returns before the device is open. The sink opens it on its own thread, reopens
   * it a bounded number of times when it fails, and logs whether it plays.
   *
   * @param error Set to a plain-English reason when the return value is null.
   * @return The sink, or null when its thread could not be created.
   */
  std::unique_ptr<mic_sink_t> open_microphone_sink(std::string &error);

  /**
   * @brief Put back the default recording devices an earlier stream couldn't.
   *
   * The sink makes the Streaming Microphone the default recording device while a client
   * uses it, and records the previous devices first. They're still on record if Caracal
   * crashed, or if they were away when the stream ended. Called once at launch, when no
   * stream can be using it. A role that has been changed since is left alone.
   */
  void restore_recording_default();

  /**
   * @brief Put the Streaming Microphone into the format the client sends.
   *
   * Called once at launch. The driver bridges its playback and recording pins
   * with a raw byte FIFO and converts nothing, so the two must agree exactly or
   * what comes out is the right bytes read at the wrong rate. Setting both to
   * 48 kHz mono, which is what the client encodes and what Opus decodes, means
   * the steady state converts nothing anywhere.
   *
   * Best effort and never fatal. A machine without the driver, or an endpoint
   * something else is holding, is left alone; the stream path reads whatever
   * the pins are actually set to when it opens them and matches that instead.
   */
  void prepare_microphone();

}  // namespace platf::steam_audio
