/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <vector>

// local includes
#include "platform/common.h"
#include "thread_safe.h"

namespace input {
  struct input_t;

  /**
   * @brief Write a debug log representation of the input packet.
   *
   * @param input Raw input packet to format for logging.
   */
  void print(void *input);
  /**
   * @brief Reset stream input state after a client disconnect or shutdown.
   *
   * @param input Shared stream input state to reset.
   */
  void reset(std::shared_ptr<input_t> &input);

  /**
   * @brief Check that a raw input packet is long enough for the type its header names.
   *
   * Applied to every packet before it is queued, because the code that handles one
   * casts the bytes to a packet struct and reads fields from it. Types the host does
   * not act on only need a header. A text packet is checked against its own size field
   * and the 32 byte limit the protocol puts on it.
   *
   * @param data Decrypted input message, header included.
   * @return True when the packet can be handled without reading past its end.
   */
  bool packet_well_formed(const std::vector<std::uint8_t> &data);

  /**
   * @brief Queue a raw input message for platform passthrough.
   *
   * Messages that fail packet_well_formed() are dropped.
   */
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data);

  /**
   * @brief Initialize global input resources and platform backends.
   *
   * @return Cleanup handle for initialized input resources, or null if none are required.
   */
  [[nodiscard]] std::unique_ptr<platf::deinit_t> init();

  /**
   * @brief Probe whether the platform can create virtual gamepads.
   *
   * @return True when at least one configured gamepad backend is available.
   */
  bool probe_gamepads();

  /**
   * @brief Allocate and initialize platform input state for a stream.
   *
   * @param mail Mailbox used to exchange messages with worker threads.
   * @return Shared input state bound to the stream mailbox.
   */
  std::shared_ptr<input_t> alloc(safe::mail_t mail);

  /**
   * @brief Produce one net-zero host cursor update after capture is ready.
   *
   * Desktop Duplication only reports damage that occurs after its duplication
   * object exists. The video path calls this once per stream after that point.
   */
  void nudge_host();

  /**
   * @brief Native cursor state normalized to the active capture display.
   *
   * Coordinates use a top-left origin and the Cursor Sync 0...65535 range.
   */
  struct cursor_sync_state_t {
    std::uint32_t x;  ///< Normalized horizontal position.
    std::uint32_t y;  ///< Normalized vertical position.
    int screen_x;  ///< Native virtual-desktop X coordinate.
    int screen_y;  ///< Native virtual-desktop Y coordinate.
    int capture_left;  ///< Left edge of the captured display.
    int capture_top;  ///< Top edge of the captured display.
    int capture_right;  ///< Exclusive right edge of the captured display.
    int capture_bottom;  ///< Exclusive bottom edge of the captured display.
    bool cursor_hidden;  ///< Whether the native Windows cursor is hidden.
    bool cursor_clipped;  ///< Whether Windows confines the native cursor.
    bool buttons_down;  ///< Whether any native mouse button is held.
  };

  /**
   * @brief Read the Windows cursor and capture geometry for Cursor Sync.
   */
  std::optional<cursor_sync_state_t> cursor_sync_state(std::shared_ptr<input_t> &input);

  /**
   * @brief Place the Windows cursor from normalized top-left coordinates.
   */
  bool cursor_sync_set_position(std::shared_ptr<input_t> &input, std::uint32_t x, std::uint32_t y);

  /**
   * @brief Touchscreen coordinate bounds used to scale absolute input.
   */
  struct touch_port_t: public platf::touch_port_t {
    int env_width;  ///< Width of the full capture environment in physical pixels.
    int env_height;  ///< Height of the full capture environment in physical pixels.

    // Offset x and y coordinates of the client
    float client_offsetX;  ///< Horizontal client viewport offset used when scaling touch input.
    float client_offsetY;  ///< Vertical client viewport offset used when scaling touch input.

    float scalar_inv;  ///< Inverse scale factor from client coordinates to display coordinates.
    float scalar_tpcoords;  ///< Scale factor from client coordinates to touch-port coordinates.

    int env_logical_width;  ///< Width of the full capture environment after display scaling.
    int env_logical_height;  ///< Height of the full capture environment after display scaling.

    /**
     * @brief Check whether the touch-port bounds are initialized.
     */
    explicit operator bool() const {
      return width != 0 && height != 0 && env_width != 0 && env_height != 0;
    }
  };

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);
}  // namespace input
