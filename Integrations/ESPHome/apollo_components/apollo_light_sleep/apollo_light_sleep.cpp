#include "apollo_light_sleep.h"

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_sleep.h"
#include "esp_wifi.h"
#include "hal/gpio_ll.h"
#include "hal/rtc_io_hal.h"
#include "soc/gpio_struct.h"

#include "esphome/components/esp32_ble_server/ble_server.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::apollo_light_sleep {

static const char *const TAG = "light_sleep";

// Loop interval while light sleep is allowed; the watchdog caps it at 2 s
static constexpr uint32_t IDLE_LOOP_INTERVAL_MS = 1000;
static constexpr uint32_t AWAKE_LOOP_INTERVAL_MS = 16;
// After a button or light change, stay awake at least this long, so the
// policy does not drop the lock between a press and the song it starts
static constexpr uint32_t POKE_HOLD_MS = 3000;
// While sleep is allowed, time asleep is checked over windows this long; less
// than the minimum share means something else keeps the chip awake
static constexpr uint32_t CHECK_WINDOW_MS = 60000;
static constexpr uint32_t CHECK_MIN_PERCENT = 20;

static constexpr gpio_num_t LED_DATA_PIN = GPIO_NUM_3;
static constexpr gpio_num_t BUZZER_PIN = GPIO_NUM_6;

// Total time asleep in us, written by the sleep exit callback. Wraps after
// 71 minutes, which the unsigned difference over one window handles.
static DRAM_ATTR volatile uint32_t slept_us_total = 0;

static esp_err_t IRAM_ATTR on_sleep_exit(int64_t slept_us, void *) {
  slept_us_total = slept_us_total + (uint32_t) slept_us;
  return ESP_OK;
}

// TODO: remove everything down to setup_button_wake(), its call in setup() and
// the use_interrupt overrides in H-3.yaml once esphome/esphome#21074 is merged
// and released. Same approach as that PR: light sleep only wakes on a level, so
// the edge interrupt is emulated with a level interrupt that always waits for
// the level the pin is not at now.

// Song buttons 1-3 (GPIO7, GPIO5, GPIO4) and BOOT (GPIO9)
static constexpr gpio_num_t BUTTON_PINS[] = {GPIO_NUM_4, GPIO_NUM_5, GPIO_NUM_7, GPIO_NUM_9};

static inline void IRAM_ATTR wait_for_level(gpio_num_t pin, gpio_int_type_t type) {
  gpio_ll_set_intr_type(&GPIO, pin, type);
  // GPIO0-7 on the C6 are also LP IOs with the same number, and those have
  // their own wake level
  if (pin <= GPIO_NUM_7)
    rtcio_hal_wakeup_enable(pin, type);
}

static void IRAM_ATTR button_isr(void *arg) {
  const auto pin = static_cast<gpio_num_t>(reinterpret_cast<uintptr_t>(arg));
  wait_for_level(pin, gpio_ll_get_level(&GPIO, pin) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
  // The binary sensors read the pins on the loop pass this triggers
  wake_loop_any_context();
}

static void setup_button_wake() {
  // Nothing else uses GPIO interrupts here: ESPHome treats an already
  // installed service as an error
  esp_err_t err = gpio_install_isr_service(ESP_INTR_FLAG_LEVEL3);
  for (gpio_num_t pin : BUTTON_PINS) {
    if (err != ESP_OK)
      break;
    // Also keeps the pin and its pull connected in light sleep
    err = gpio_wakeup_enable(pin, gpio_get_level(pin) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
    if (err == ESP_OK)
      err = gpio_isr_handler_add(pin, button_isr, reinterpret_cast<void *>(static_cast<uintptr_t>(pin)));
  }
  if (err == ESP_OK)
    err = esp_sleep_enable_gpio_wakeup();
  if (err != ESP_OK)
    ESP_LOGE(TAG, "Setting up button wake failed: %s", esp_err_to_name(err));
}

void ApolloLightSleep::setup() {
  esp_err_t err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "apollo_awake", &this->lock_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Creating the awake lock failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  esp_pm_lock_acquire(this->lock_);
  this->held_ = true;

  setup_button_wake();
  // ESP-IDF disconnects pins in light sleep. ESPHome opts out for the pins it
  // sets up, such as LED power, but the RMT and LEDC drivers do not. Floating,
  // noise could change the color of lit LEDs or make the buzzer tick.
  gpio_sleep_sel_dis(LED_DATA_PIN);
  gpio_sleep_sel_dis(BUZZER_PIN);
  esp_pm_sleep_cbs_register_config_t cbs{};
  cbs.exit_cb = on_sleep_exit;
  err = esp_pm_light_sleep_register_cbs(&cbs);
  if (err != ESP_OK)
    ESP_LOGE(TAG, "Registering the sleep callback failed: %s", esp_err_to_name(err));

  for (auto *light : App.get_lights())
    light->add_remote_values_listener(this);
  ota::get_global_ota_callback()->add_global_state_listener(this);
}

void ApolloLightSleep::dump_config() { ESP_LOGCONFIG(TAG, "Apollo Light Sleep"); }

void ApolloLightSleep::set_awake_(const char *reason) {
  const bool awake = reason != nullptr;
  if (this->lock_ == nullptr || awake == this->held_)
    return;
  if (awake) {
    esp_pm_lock_acquire(this->lock_);
    App.set_loop_interval(AWAKE_LOOP_INTERVAL_MS);
    ESP_LOGI(TAG, "Awake: %s", reason);
  } else {
    App.set_loop_interval(IDLE_LOOP_INTERVAL_MS);
    this->window_start_ = millis();
    this->window_slept_us_ = slept_us_total;
    this->blocked_ = false;
    esp_pm_lock_release(this->lock_);
    ESP_LOGI(TAG, "Light sleep allowed");
  }
  this->held_ = awake;
}

void ApolloLightSleep::poke(const char *reason) {
  this->poked_at_ = millis();
  this->set_awake_(reason);
}

// A steady light does not count: the LEDs hold their color on their own
static bool any_light_animating() {
  for (auto *light : App.get_lights()) {
    if (light->get_current_effect_index() != 0 || light->is_transitioning())
      return true;
  }
  return false;
}

const char *ApolloLightSleep::update(const char *reason) {
  if (any_light_animating()) {
    reason = "Light effect";
  } else if (reason == nullptr && millis() - this->poked_at_ < POKE_HOLD_MS) {
    reason = "Recent activity";
  } else if (reason == nullptr && this->usb_connected()) {
    // USB keeps the chip awake anyway, and Improv over USB needs the fast loop
    reason = "USB";
  }
  this->set_awake_(reason);
  if (reason != nullptr)
    return reason;
  return this->sleep_blocked_() ? "Unknown" : "None";
}

bool ApolloLightSleep::usb_connected() const { return usb_serial_jtag_is_connected(); }

bool ApolloLightSleep::setup_in_use() const {
  wifi_sta_list_t clients{};
  if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num > 0)
    return true;
  auto *server = esp32_ble_server::global_ble_server;
  return server != nullptr && server->get_client_count() > 0;
}

bool ApolloLightSleep::sleep_blocked_() {
  const uint32_t elapsed = millis() - this->window_start_;
  if (elapsed >= CHECK_WINDOW_MS) {
    const uint32_t percent = (slept_us_total - this->window_slept_us_) / 10 / elapsed;
    const bool blocked = percent < CHECK_MIN_PERCENT;
    if (blocked != this->blocked_)
      ESP_LOGI(TAG, "Asleep %u%% of the last minute", (unsigned) percent);
    this->blocked_ = blocked;
    this->window_start_ += elapsed;
    this->window_slept_us_ = slept_us_total;
  }
  return this->blocked_;
}

}  // namespace esphome::apollo_light_sleep
