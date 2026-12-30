#ifndef QMI8658_GRAVITY_H
#define QMI8658_GRAVITY_H

#include <driver/i2c_master.h>

#include <cstddef>
#include <cstdint>

/* QMI8658 六轴传感器的最小加速度计驱动（仅用于重力方向识别）。 */
class Qmi8658GravitySensor {
public:
    /* 探测 0x6B / 0x6A 并配置为 ±4g、低功耗 21Hz、仅加速度计工作。 */
    bool Initialize(i2c_master_bus_handle_t bus);
    uint8_t address() const { return address_; }
    /* 读取三轴加速度（单位 g）。 */
    bool ReadAccel(float& ax, float& ay, float& az) const;

private:
    i2c_master_dev_handle_t dev_ = nullptr;
    uint8_t address_ = 0;

    bool WriteReg(uint8_t reg, uint8_t value) const;
    bool ReadRegs(uint8_t reg, uint8_t* buffer, size_t length) const;
};

/* 基于重力加速度的四向自动旋转判定：平放/斜靠/晃动/触摸操作时保持当前方向，
 * 方向稳定一段时间后才切换，避免在 45° 边界来回抖动。 */
class GravityOrientationTracker {
public:
    /* 返回 true 表示稳定方向发生变化，此时 quadrant() 为最新象限（0..3，对应 LVGL 0/90/180/270）。 */
    bool Update(float ax, float ay, float az, int64_t now_ms, bool interacting);
    int quadrant() const { return quadrant_; }
    /* 当前采样是否为有效直立方向（非平放、非 45° 模糊区、非晃动、非触摸）。 */
    bool upright() const { return upright_; }

private:
    static constexpr int kUndecided = 4;

    int quadrant_ = 0;
    int candidate_ = kUndecided;
    int64_t candidate_since_ms_ = 0;
    bool upright_ = false;
};

/* 屏幕平放姿态判定（区分正面朝上 / 正面朝下）。
 * 本板实测：屏幕平放时，正面朝上（屏幕朝上）az > 0（约 +1g），正面朝下 az < 0（约 -1g）。
 * 姿态稳定一段时间后才确认；仅在进入平放姿态时触发一次，离开平放后重新武装。 */
class GravityFlatTracker {
public:
    enum Gesture {
        kNone = 0,
        kFaceUp = 1,
        kFaceDown = -1,
    };

    /* 返回本次新进入的平放手势（kFaceUp / kFaceDown）；保持原姿态或离开平放返回 kNone。 */
    int Update(float ax, float ay, float az, int64_t now_ms);
    /* 当前是否处于已确认的平放姿态（正面朝上或朝下）。 */
    bool flat() const { return state_ == kFaceUp || state_ == kFaceDown; }

private:
    int state_ = kNone;
    int candidate_ = kNone;
    int64_t candidate_since_ms_ = 0;
};

#endif  // QMI8658_GRAVITY_H
