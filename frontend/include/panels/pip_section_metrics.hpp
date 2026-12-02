/**
 * Lollypop C++ - PiP Section Metrics
 *
 * Shared sizes for the single replaceable PiP section. Keeping these together
 * prevents the host and queue component from drifting apart.
 */

#pragma once

namespace lollypop {

constexpr int kPipSectionHeight = 120;
constexpr int kPipQueueRowHeight = 60;
constexpr int kPipQueueArtworkSize = 48;

} // namespace lollypop
