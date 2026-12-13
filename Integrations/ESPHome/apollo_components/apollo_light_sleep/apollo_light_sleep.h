// Keeps the H-3 ornament on Wi-Fi in automatic light sleep.
//
// ESP-IDF light-sleeps whenever no task is runnable and no power management
// lock is held. This component adds four things on top of
// esp32_power_management:
//
// - An "awake" lock (ESP_PM_NO_LIGHT_SLEEP), held while update() finds a
//   reason to stay up. With the lock held the main loop also runs at its normal
//   16 ms; without it the loop runs once a second, since sockets, button
//   interrupts and timers wake it early anyway.
// - Button wake, until ESPHome has it (see the TODO in the .cpp).
// - A check that the chip really sleeps while the lock is released.
// - Listeners that take the lock as soon as a button or light changes or a
//   firmware update runs, instead of on the next loop.

#pragma once

#include "esp_pm.h"

#include "esphome/core/component.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/light/light_state.h"
#include "esphome/components/ota/ota_backend.h"

namespace esphome::apollo_light_sleep {

class ApolloLightSleep : public Component,
                         public light::LightRemoteValuesListener,
                         public ota::OTAGlobalStateListener {
 public:
  // Starts with the lock held: the policy releases it once nothing needs the
  // ornament awake
  void setup() override;
  void dump_config() override;
  // After the buttons: setting up their pins turns off interrupts and wake
  float get_setup_priority() const override { return setup_priority::DATA; }

  void add_button(binary_sensor::BinarySensor *button) {
    button->add_on_state_callback([this](bool) { this->poke("button"); });
  }
  void on_light_remote_values_update() override { this->poke("light changed"); }
  void on_ota_global_state(ota::OTAState, float, uint8_t, ota::OTAComponent *) override {
    this->poke("firmware update");
  }

  // Call on every loop with a reason to stay awake, or null if there is none
  // besides light effects, recent activity and USB, which are checked here.
  // Returns the resulting reason as text for a sensor.
  const char *update(const char *reason);
  // Something happened: stay awake now and for 3 s
  void poke(const char *reason);
  // Connected to a computer; a charger does not count
  bool usb_connected() const;
  // A device is connected to the hotspot or to Improv over Bluetooth
  bool setup_in_use() const;

 protected:
  // Takes the awake lock, or releases it if reason is null, and sets the loop
  // interval to match. reason is only logged when the state changes.
  void set_awake_(const char *reason);
  // True if the chip barely slept in the last full window. Only call while
  // the lock is released.
  bool sleep_blocked_();

  esp_pm_lock_handle_t lock_{nullptr};
  bool held_{false};
  bool blocked_{false};
  uint32_t poked_at_{0};
  uint32_t window_start_{0};
  uint32_t window_slept_us_{0};
};

}  // namespace esphome::apollo_light_sleep
