/**
 * @file
 * @brief Motion-time estimation for travel candidate scoring (intelligent Z motion, phase 6).
 *
 * Pure math helpers: given machine velocity/acceleration/jerk limits and a requested feedrate,
 * estimate the wall-clock time of a straight move or a 3D polyline. Used by
 * GCodeGenerator::estimate_travel_candidate_time() to compare existing safe travel candidates
 * (direct + retraction/hop vs. avoid-crossing-perimeters detour) by estimated motion time
 * instead of XY distance alone. All inputs and outputs are in millimetres / seconds.
 *
 * Modeling conventions (deliberately conservative and deterministic):
 *  - A velocity limit of 0 means "no limit" (the time estimator's convention).
 *  - Combined XYZ moves are capped per axis component: vmax_path <= vmax_axis * L / |d_axis|,
 *    mirroring the axis-component constraint a real firmware (Klipper) applies. The whole move
 *    is NOT clamped to the most restrictive axis limit.
 *  - Acceleration is capped the same way; if no acceleration is known the move is priced at
 *    cruise speed (instant acceleration).
 *  - Junction (corner) velocities between consecutive segments are bounded by the per-axis
 *    jerk projected onto the segment direction; candidate start and end are at rest.
 */

#ifndef slic3r_GCode_MotionTime_hpp_
#define slic3r_GCode_MotionTime_hpp_

#include <vector>
#include <cstdint>

#include "libslic3r/Point.hpp"

namespace Slic3r {
class FullPrintConfig;
namespace GCode::MotionTime {

struct MotionLimits
{
    bool   limits_known{false}; // machine limits available and applicable
    // mm/s; 0 = unlimited (estimator convention)
    double vmax_x{0}, vmax_y{0}, vmax_z{0};
    // mm/s^2; 0 = unlimited
    double accel_x{0}, accel_y{0}, accel_z{0};
    // mm/s junction velocities (jerk); 0 = no bound
    double jerk_x{0}, jerk_y{0}, jerk_z{0};
    // requested travel feedrate (mm/s) and travel acceleration (mm/s^2)
    double travel_speed{0};
    double travel_acceleration{0};
};

// Build the limits from a (full) print config. usage_limits_active selects whether the machine
// limit vectors are applied (machine_limits_usage != Ignore); requested speeds always apply.
MotionLimits make_motion_limits(const FullPrintConfig &config, bool usage_limits_active);

// Time (s) of one straight move with the given axis deltas (mm), entry/exit velocities (mm/s),
// most restrictive applicable axis component caps, and trapezoidal acceleration profile.
double move_time_mm(double dx, double dy, double dz, double v_in, double v_out,
                    const MotionLimits &lim, double requested_speed);

// Time (s) of a 3D polyline (mm). Starts and ends at rest; interior junction velocities are
// bounded by the jerk-projected segment velocities of both adjacent segments.
double polyline_time_mm(const std::vector<Vec3d> &pts, const MotionLimits &lim, double requested_speed);

// Number of Z direction reversals (sign changes) in a sequence of signed Z deltas (mm).
// Zero-length deltas are ignored.
int z_reversals(const std::vector<double> &z_deltas);

} // namespace GCode::MotionTime
} // namespace Slic3r

#endif // slic3r_GCode_MotionTime_hpp_
