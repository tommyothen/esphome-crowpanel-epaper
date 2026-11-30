#pragma once

#include <driver/spi_master.h>

#include "esphome/components/crowpanel_epaper/crowpanel_epaper.h"

namespace esphome::crowpanel_213_v1_2 {

/**
 * ELECROW CrowPanel ESP32-S3 2.13" e-paper, hardware V1.2: 122x250, four or seven greys.
 * CrowPanelBase holds what the CrowPanel drivers share; this is the panel's controller.
 *
 * The controller answers as a black and white member of the 4.2"'s UC8276C family. Elecrow names
 * it JD79661, though the JD79661 datasheet describes a colour part with other commands; what is
 * here was worked out from Elecrow's code and by timing refreshes. Every refresh runs a waveform
 * this driver loads, into the same five registers in the same order (VCOM, WW, black to white,
 * white to black, BB). A table here is seven groups of eight bytes: a repeat count; the levels of
 * four phases, two bits each from the top (0 V, VSH 01 drives black, VSL 10 white); phase A's and
 * B's frames and their repeat; then C's and D's and theirs. The refresh runs as long as its longest
 * table. The waveforms are kept in the 4.2" driver's seven-byte groups, levels in each phase's top
 * bits, and repacked as they load.
 *
 * The controller swaps its two RAM banks' roles, old and new, with every refresh, starting afresh
 * at each hardware reset: its second refresh after one reads 0x10 as new and 0x13 as old, which
 * swaps which of 0x22 and 0x23 a changing pixel runs. Elecrow's code swaps the two tables every
 * refresh; so does this driver, counting refreshes from each reset.
 *
 * Its RAM rows are 128 pixels, of which the glass shows the first 122, so the base keeps 128 and
 * draws within 122. An update resets and initialises the controller unless the last one left it
 * so, sends the planes, and refreshes, leaving the ±15 V supplies on for a few seconds in case
 * another update follows. A refresh with no waveform loaded never finishes, so every one loads its
 * own. After every update the driver writes the glass's black and white reading to both planes;
 * the RAM survives a hardware reset, and through deep sleep the controller stays in standby with
 * the panel's power and reset pins held high.
 */
class CrowPanel213V1_2 : public crowpanel_epaper::CrowPanelBase {
 public:
  static constexpr uint16_t WIDTH = 128;  // the RAM's
  static constexpr uint16_t VISIBLE_WIDTH = 122;
  static constexpr uint16_t HEIGHT = 250;
  static constexpr size_t PLANE_ROW = WIDTH / 8;  // a RAM plane's row: 8 pixels a byte
  static constexpr size_t WAVEFORM = 5 * 42;      // five tables of six seven-byte groups, as kept

  CrowPanel213V1_2() : CrowPanelBase("CrowPanel 2.13", WIDTH, HEIGHT, VISIBLE_WIDTH) { this->frame_rate_ = 0x09; }

  // The temperature the panel sensed when its supplies last came on, in °C; NAN before then.
  float panel_temperature() const { return this->panel_celsius_; }

 protected:
  static constexpr size_t BIT_PLANE = PLANE_ROW * HEIGHT;  // a bit a pixel
  static constexpr size_t ROWS_A_WRITE = 32;

  bool reset() override;
  bool initialise(bool partial) override;
  void refresh_screen(bool partial) override;
  void power_on() override;
  void deep_sleep() override;

  bool send_planes_(const Source &old_source, const Source &new_source) override;
  bool send_own_planes_(Pass pass) override;
  void start_pass_(Pass pass) override;
  // A hardware reset, which switches the supplies off and the registers back to their defaults but
  // keeps the RAM.
  void reset_controllers_() override;
  // A hardware reset pulse, then up to 100 ms for BUSY to say the controller is ready.
  void pulse_reset_();
  // The panel's power off for ms, every line to it floating, and back on.
  void cut_power_(uint32_t ms);
  void settle_now_() override;
  void prepare_for_sleep_(bool settled) override;
  void setup_controllers_() override { this->add_reader_(); }
  const GlideTuning *glide_tuning_() const override;
  float speed_() const override;
  void restore_reading_() override;

  void send_init_();
  // Load a waveform's five tables at a frame rate.
  void load_waveform_(const uint8_t *waveform, uint8_t frame_rate);
  // This update's frame rates, from the temperature.
  void set_frame_rates_();
  void add_reader_();
  void read_panel_temperature_();
  void wind_down_();
  void switch_supplies_on_();
  void switch_supplies_off_();

  // Starts the refresh loaded, counting it towards the banks' swap.
  void start_refresh_();

  bool ready_{false};        // the controller has been reset and initialised
  bool swapped_{false};      // the next refresh reads the banks the other way round
  uint8_t half_rate_{0x1A};  // the seven-grey half steps', and the steps themselves
  uint8_t half_to_black_[WAVEFORM]{};
  uint8_t half_to_white_[WAVEFORM]{};
  bool read_temperature_{false};  // the supplies have just come on, so the sensor has a new reading
  float panel_celsius_{NAN};
  spi_device_handle_t reader_{nullptr};
};

}  // namespace esphome::crowpanel_213_v1_2
