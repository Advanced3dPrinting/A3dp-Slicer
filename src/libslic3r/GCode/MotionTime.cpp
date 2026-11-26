#include "GCode/MotionTime.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "libslic3r/PrintConfig.hpp"

namespace Slic3r::GCode::MotionTime {

static constexpr double INV_INF = std::numeric_limits<double>::max();

MotionLimits make_motion_limits(const FullPrintConfig &config, bool usage_limits_active)
{
    MotionLimits lim;
    lim.limits_known         = usage_limits_active;
    lim.travel_speed         = config.get_computed_value("travel_speed");
    lim.travel_acceleration  = std::max(0., config.get_computed_value("travel_acceleration"));
    if (usage_limits_active) {
        // [normal] (index 0) entries, estimator convention: 0 / empty = "no limit".
        lim.vmax_x   = config.machine_max_feedrate_x.get_at(0);
        lim.vmax_y   = config.machine_max_feedrate_y.get_at(0);
        lim.vmax_z   = config.machine_max_feedrate_z.get_at(0);
        lim.accel_x  = config.machine_max_acceleration_x.get_at(0);
        lim.accel_y  = config.machine_max_acceleration_y.get_at(0);
        lim.accel_z  = config.machine_max_acceleration_z.get_at(0);
        lim.jerk_x   = config.machine_max_jerk_x.get_at(0);
        lim.jerk_y   = config.machine_max_jerk_y.get_at(0);
        lim.jerk_z   = config.machine_max_jerk_z.get_at(0);
    }
    return lim;
}

static double axis_component_cap(double limit, double length, double delta)
{
    if (limit > 0 && length > EPSILON && std::abs(delta) > EPSILON)
        return limit * length / std::abs(delta);
    return INV_INF;
}

double move_time_mm(double dx, double dy, double dz, double v_in, double v_out,
                    const MotionLimits &lim, double requested_speed)
{
    const double L = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (L < EPSILON)
        return 0.;

    // Requested path velocity, capped by the projected per-axis machine feedrates.
    double vmax = requested_speed > 0 ? requested_speed : lim.travel_speed;
    if (vmax <= 0)
        vmax = INV_INF;
    vmax = std::min(vmax, axis_component_cap(lim.vmax_x, L, dx));
    vmax = std::min(vmax, axis_component_cap(lim.vmax_y, L, dy));
    vmax = std::min(vmax, axis_component_cap(lim.vmax_z, L, dz));
    if (vmax <= 0) // a zero machine limit on an active axis can only mean "no limit" for scoring
        vmax = INV_INF;

    // Acceleration: requested travel acceleration, capped by projected per-axis machine limits.
    double accel = lim.travel_acceleration;
    accel = std::min(accel == 0 ? INV_INF : accel, axis_component_cap(lim.accel_x, L, dx));
    accel = std::min(accel == 0 ? INV_INF : accel, axis_component_cap(lim.accel_y, L, dy));
    accel = std::min(accel == 0 ? INV_INF : accel, axis_component_cap(lim.accel_z, L, dz));

    v_in  = std::min(v_in,  vmax);
    v_out = std::min(v_out, vmax);

    if (accel >= INV_INF || accel <= 0)
        // No usable acceleration model: cruise the whole move at the capped velocity.
        return L / vmax;

    // Trapezoidal profile between v_in and v_out with peak vmax.
    const double d_need_in  = (v_out * v_out - v_in * v_in) / (2. * accel); // len to reach v_out monotonically
    if (v_out > v_in && L < d_need_in)
        return (std::sqrt(v_in * v_in + 2. * accel * L) - v_in) / accel;
    if (v_in > v_out) {
        // Too short to decelerate all the way down to v_out: end at the reachable velocity.
        const double d_need_out = (v_in * v_in - v_out * v_out) / (2. * accel);
        if (L < d_need_out) {
            const double v_end = std::sqrt(std::max(0., v_in * v_in - 2. * accel * L));
            return (v_in - v_end) / accel;
        }
    }
    const double d_acc = (vmax * vmax - v_in * v_in) / (2. * accel);
    const double d_dec = (vmax * vmax - v_out * v_out) / (2. * accel);
    if (d_acc + d_dec <= L) {
        return (vmax - v_in) / accel + (vmax - v_out) / accel + (L - d_acc - d_dec) / vmax;
    }
    // Triangular profile: peak velocity v_p between v_in and v_out.
    const double v_p = std::sqrt((2. * accel * L + v_in * v_in + v_out * v_out) / 2.);
    if (v_p <= std::max(v_in, v_out) + EPSILON) {
        // Move too short to matter; monotonic approximation.
        const double v_hi = std::max(v_in, v_out);
        const double v_lo = std::min(v_in, v_out);
        return std::max(0., (v_hi - v_lo) / accel);
    }
    return (v_p - v_in) / accel + (v_p - v_out) / accel;
}

double polyline_time_mm(const std::vector<Vec3d> &pts, const MotionLimits &lim, double requested_speed)
{
    if (pts.size() < 2)
        return 0.;
    const size_t seg_count = pts.size() - 1;
    std::vector<Vec3d> deltas(seg_count);
    std::vector<double> seg_len(seg_count);
    std::vector<Vec3d> unit(seg_count);
    double total = 0.;
    for (size_t i = 0; i < seg_count; ++i) {
        deltas[i]  = pts[i + 1] - pts[i];
        seg_len[i] = deltas[i].norm();
        if (seg_len[i] < EPSILON)
            continue;
        unit[i] = deltas[i] / seg_len[i];
    }
    // Junction velocity between consecutive segments: the per-axis jerk bounds the velocity
    // CHANGE at the corner, |dv_axis| = v * |u2_axis - u1_axis| <= jerk_axis, so
    // v_junction = min over axes of jerk_axis / |u2_axis - u1_axis|. Near-collinear segments
    // are therefore not penalized (direction change ~0), sharp corners are.
    auto junction_velocity = [&](size_t i, size_t j) {
        double v = INV_INF;
        const Vec3d du = unit[j] - unit[i];
        if (lim.jerk_x > 0. && std::abs(du.x()) > 1e-6) v = std::min(v, lim.jerk_x / std::abs(du.x()));
        if (lim.jerk_y > 0. && std::abs(du.y()) > 1e-6) v = std::min(v, lim.jerk_y / std::abs(du.y()));
        if (lim.jerk_z > 0. && std::abs(du.z()) > 1e-6) v = std::min(v, lim.jerk_z / std::abs(du.z()));
        return v;
    };
    for (size_t i = 0; i < seg_count; ++i) {
        if (seg_len[i] < EPSILON)
            continue;
        const double v_in  = (i == 0) ? 0. : junction_velocity(i - 1, i);
        const double v_out = (i + 1 == seg_count) ? 0. : junction_velocity(i, i + 1);
        total += move_time_mm(deltas[i].x(), deltas[i].y(), deltas[i].z(), v_in, v_out, lim, requested_speed);
    }
    return total;
}

int z_reversals(const std::vector<double> &z_deltas)
{
    int reversals      = 0;
    int last_direction = 0;
    for (double dz : z_deltas) {
        if (std::abs(dz) < EPSILON)
            continue;
        const int direction = dz > 0 ? 1 : -1;
        if (last_direction != 0 && direction != last_direction)
            ++reversals;
        last_direction = direction;
    }
    return reversals;
}

} // namespace Slic3r::GCode::MotionTime
