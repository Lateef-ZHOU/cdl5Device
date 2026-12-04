#pragma once
#include <array>
#include <cstdint>

namespace Cdl5 {
// PL 0x26111901 的固定契约（Profile 7、10 kHz）：ADC0 按 6/15/30/60 m 四种门宽输出四路，各 240 门 × 240 频点；
// 每门以起点为斜距、等距排列。这里不存放连接或可编辑界面状态。
inline constexpr int Profile = 7;
inline constexpr int RateHz = 10000;
inline constexpr int Rows = 240;
inline constexpr int Columns = 240;
inline constexpr int Lanes = 6;
inline constexpr int Channels = 4;
inline constexpr double RangeStartM = 0.0; // 第 0 门斜距；各路第 k 门 = RangeStartM + k·门宽
inline constexpr std::array<int, Channels> GateSpacingM{6, 15, 30, 60};
// FPGA 累积计数寄存器 16 位：65535 次触发折合的整秒数。
inline constexpr int MaxAccumSeconds = 65535 / RateHz;
inline constexpr std::uint32_t FrameFormat = 0x05040000u | (std::uint32_t(Lanes) << 8) | ((1u << Channels) - 1);
// 零风速参考频率（MHz），四路共用。是否落在频带内属硬件配置，软件照常换算风速。
inline constexpr double ZeroWindReferenceMHz = 80.0;
inline constexpr int CoarseFitMaxIter = 5; // Hann 谱粗拟合的迭代上限。
} // namespace Cdl5
