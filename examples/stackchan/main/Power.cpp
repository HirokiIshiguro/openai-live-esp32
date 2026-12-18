// SPDX-License-Identifier: Apache-2.0
#include "Power.hpp"
#include "bsp/m5stack_core_s3.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace stackchan {
namespace {
constexpr uint8_t ENABLE = 0x41, STATUS = 0x49;
i2c_master_dev_handle_t pmu = nullptr;
PowerKey key;
bool read_reg(uint8_t reg, uint8_t &value) {
  return i2c_master_transmit_receive(pmu, &reg, 1, &value, 1, 30) == ESP_OK;
}
bool write_reg(uint8_t reg, uint8_t value) {
  const uint8_t data[]{reg, value};
  return i2c_master_transmit(pmu, data, sizeof(data), 30) == ESP_OK;
}
} // namespace
bool power_init() {
  // CoreS3 AXP2101. Do not change the PMIC's power-off timing or rails.
  i2c_device_config_t cfg{};
  cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  cfg.device_address = 0x34;
  cfg.scl_speed_hz = 400000;
  if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &pmu) != ESP_OK)
    return false;
  uint8_t id = 0, enabled = 0;
  bool ok = read_reg(0x03, id) && id == 0x4a && read_reg(ENABLE, enabled) &&
            write_reg(ENABLE, enabled | PowerKey::SHORT) &&
            read_reg(ENABLE, enabled) && (enabled & PowerKey::SHORT) &&
            write_reg(STATUS, PowerKey::SHORT | PowerKey::LONG);
  ESP_LOGI("StackPower", "AXP2101 id=%02x short_press=%d", id, ok);
  return ok;
}
bool power_click() {
  uint8_t status = 0;
  return read_reg(STATUS, status) &&
         key.consume(status, esp_timer_get_time(),
                     [](uint8_t bits) { return write_reg(STATUS, bits); });
}
} // namespace stackchan
