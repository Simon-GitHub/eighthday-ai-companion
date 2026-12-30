#include "qmi8658_gravity.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>

namespace {

constexpr const char* kTag = "Qmi8658Gravity";

constexpr uint8_t kRegWhoAmI = 0x00;
constexpr uint8_t kRegCtrl1 = 0x02;
constexpr uint8_t kRegCtrl2 = 0x03;
constexpr uint8_t kRegCtrl7 = 0x08;
constexpr uint8_t kRegReset = 0x60;
constexpr uint8_t kRegAccelStart = 0x35;  // AX_L..AZ_H

constexpr uint8_t kWhoAmIValue = 0x05;
constexpr uint8_t kResetDefault = 0xB0;
constexpr uint8_t kCtrl1AddrAutoIncrement = 0x40;  // ADDR_AI：I2C 连续读地址自增，小端
constexpr uint8_t kCtrl2Accel4G = 0x10;            // aFS = 1（±4g）
constexpr uint8_t kCtrl2AccelOdrLp21Hz = 0x0D;     // 低功耗 21Hz（仅陀螺仪关闭时可用）
constexpr uint8_t kCtrl7AccelEnable = 0x01;        // aEN=1，gEN=0
constexpr float kAccelLsbPerG = 8192.0f;           // ±4g 量程：32768 / 4
constexpr int kStableWindowMs = 400;
constexpr int kFlatStableWindowMs = 300;
constexpr float kFlatAzMinG = 0.80f;          // 平放时 |az| 至少 0.8g（倾角约 37° 以内）
constexpr float kFlatHorizontalMaxG = 0.45f;  // 水平分量上限，避免斜靠误判

}  // namespace

bool Qmi8658GravitySensor::Initialize(i2c_master_bus_handle_t bus) {
    if (dev_ != nullptr) {
        return true;
    }
    if (bus == nullptr) {
        return false;
    }

    const uint8_t candidates[] = {0x6B, 0x6A};
    for (uint8_t addr : candidates) {
        i2c_device_config_t cfg = {};
        cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        cfg.device_address = addr;
        cfg.scl_speed_hz = 400 * 1000;
        i2c_master_dev_handle_t dev = nullptr;
        if (i2c_master_bus_add_device(bus, &cfg, &dev) != ESP_OK || dev == nullptr) {
            continue;
        }
        dev_ = dev;
        uint8_t who = 0;
        if (ReadRegs(kRegWhoAmI, &who, 1) && who == kWhoAmIValue) {
            address_ = addr;
            break;
        }
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
    }
    if (dev_ == nullptr) {
        return false;
    }

    if (!WriteReg(kRegReset, kResetDefault)) {
        ESP_LOGW(kTag, "QMI8658 reset failed at 0x%02x", address_);
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    if (!WriteReg(kRegCtrl1, kCtrl1AddrAutoIncrement) ||
        !WriteReg(kRegCtrl2, kCtrl2Accel4G | kCtrl2AccelOdrLp21Hz) ||
        !WriteReg(kRegCtrl7, kCtrl7AccelEnable)) {
        ESP_LOGW(kTag, "QMI8658 configuration failed at 0x%02x", address_);
        return false;
    }
    /* 等待加速度计完成复位并输出首个有效采样。 */
    vTaskDelay(pdMS_TO_TICKS(100));
    return true;
}

bool Qmi8658GravitySensor::ReadAccel(float& ax, float& ay, float& az) const {
    uint8_t raw[6] = {};
    if (!ReadRegs(kRegAccelStart, raw, sizeof(raw))) {
        return false;
    }
    const auto to_signed = [](uint8_t lo, uint8_t hi) {
        return static_cast<int16_t>((static_cast<uint16_t>(hi) << 8) | lo);
    };
    ax = static_cast<float>(to_signed(raw[0], raw[1])) / kAccelLsbPerG;
    ay = static_cast<float>(to_signed(raw[2], raw[3])) / kAccelLsbPerG;
    az = static_cast<float>(to_signed(raw[4], raw[5])) / kAccelLsbPerG;
    return true;
}

bool Qmi8658GravitySensor::WriteReg(uint8_t reg, uint8_t value) const {
    if (dev_ == nullptr) {
        return false;
    }
    const uint8_t buffer[2] = {reg, value};
    return i2c_master_transmit(dev_, buffer, sizeof(buffer), 50) == ESP_OK;
}

bool Qmi8658GravitySensor::ReadRegs(uint8_t reg, uint8_t* buffer, size_t length) const {
    if (dev_ == nullptr || buffer == nullptr || length == 0) {
        return false;
    }
    return i2c_master_transmit_receive(dev_, &reg, 1, buffer, length, 50) == ESP_OK;
}

bool GravityOrientationTracker::Update(float ax, float ay, float az, int64_t now_ms,
                                       bool interacting) {
    const float x = std::fabs(ax);
    const float y = std::fabs(ay);
    const float g2 = ax * ax + ay * ay + az * az;
    int target = kUndecided;
    /* 与同板实测的轴向映射一致：x 轴主导看 ax 正负，y 轴主导看 ay 正负。
     * LVGL ROTATION_90 为画面逆时针 90°，象限 0..3 对应 0/90/180/270。
     * 仅当加速度接近 1g、倾角明确（远离 45° 模糊区）且屏幕未平放时判定。 */
    if (!interacting && std::isfinite(g2) && g2 >= 0.49f && g2 <= 1.69f &&
        std::max(x, y) >= 0.5f && std::fabs(x - y) >= 0.15f) {
        target = x > y ? (ax > 0.0f ? 0 : 2) : (ay > 0.0f ? 1 : 3);
    }
    upright_ = (target != kUndecided);
    if (target == kUndecided || target == quadrant_) {
        candidate_ = kUndecided;
        return false;
    }
    if (target != candidate_) {
        candidate_ = target;
        candidate_since_ms_ = now_ms;
        return false;
    }
    if (now_ms - candidate_since_ms_ < kStableWindowMs) {
        return false;
    }
    quadrant_ = target;
    candidate_ = kUndecided;
    return true;
}

int GravityFlatTracker::Update(float ax, float ay, float az, int64_t now_ms) {
    const bool finite = std::isfinite(ax) && std::isfinite(ay) && std::isfinite(az);
    const float horizontal = finite ? std::sqrt(ax * ax + ay * ay) : 1.0f;
    int observed = kNone;
    if (finite && std::fabs(az) >= kFlatAzMinG && horizontal <= kFlatHorizontalMaxG) {
        /* 本板实测：正面朝上平放 az > 0（约 +1g），正面朝下 az < 0（约 -1g）。 */
        observed = az > 0.0f ? kFaceUp : kFaceDown;
    }
    if (observed != candidate_) {
        candidate_ = observed;
        candidate_since_ms_ = now_ms;
        return kNone;
    }
    if (now_ms - candidate_since_ms_ < kFlatStableWindowMs) {
        return kNone;
    }
    if (candidate_ == state_) {
        return kNone;
    }
    state_ = candidate_;
    return state_;
}
