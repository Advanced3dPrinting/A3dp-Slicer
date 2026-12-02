#include "MillingPostProcess.hpp"
#include "../Layer.hpp"
#include "../ClipperUtils.hpp"
#include "../BoundingBox.hpp"
#include <boost/log/trivial.hpp>

namespace Slic3r {

    void MillingPostProcess::getExtrusionLoop(const Layer* layer, Polygon& poly, Polylines& entrypoints, ExtrusionEntityCollection& out_coll) {


        const coord_t milling_diameter = scale_t(this->print_config.milling_diameter.get_at(0));

        //get the longest polyline
        Polyline best_polyline;
        for (Polyline& polyline : entrypoints)
            if (polyline.size() > best_polyline.size())
                best_polyline = polyline;

        if (!entrypoints.empty() && best_polyline.size() > 3 ) {
        

            //get two pair of points that are at less than max_dist.
            int32_t first_point_extract_idx = 1;
            int32_t first_point_idx = -1;
            const coordf_t dist_max_square = coordf_t(milling_diameter) * coordf_t(milling_diameter / 4);
            coordf_t best_dist = dist_max_square;
            for (int32_t idx = 0; idx < poly.points.size(); idx++) {
                if (poly.points[idx].distance_to_square(best_polyline.points[first_point_extract_idx]) < best_dist) {
                    best_dist = poly.points[idx].distance_to_square(best_polyline.points[first_point_extract_idx]);
                    first_point_idx = idx;
                }
            }
            if (first_point_idx > -1) {
                //now search the second one
                int32_t second_point_idx = -1;
                for (int32_t idx = first_point_idx +1; idx < poly.points.size(); idx++) {
                    if (poly.points[idx].distance_to_square(poly.points[first_point_idx]) > dist_max_square) {
                        second_point_idx = idx;
                        break;
                    }
                }
                if(second_point_idx == -1)
                    for (int32_t idx = 0; idx < first_point_idx; idx++) {
                        if (poly.points[idx].distance_to_square(poly.points[first_point_idx]) > dist_max_square) {
                            second_point_idx = idx;
                            break;
                        }
                    }

                int32_t second_point_extract_idx = first_point_extract_idx;
                if (second_point_idx == -1) {
                    second_point_idx = first_point_idx;
                } else {
                    //now see if an other extract point is nearer
                    best_dist = poly.points[second_point_idx].distance_to_square(best_polyline.points[second_point_extract_idx]);
                    for (int32_t idx = 0; idx < best_polyline.points.size(); idx++) {
                        if (poly.points[second_point_idx].distance_to_square(best_polyline.points[idx]) < best_dist) {
                            best_dist = poly.points[second_point_idx].distance_to_square(best_polyline.points[idx]);
                            second_point_extract_idx = idx;
                        }
                    }
                }

                ExtrusionPath contour({ExtrusionRole::Milling});
                contour.attributes_mutable().mm3_per_mm = 0;
                contour.attributes_mutable().width = (float)this->print_config.milling_diameter.get_at(0);
                contour.attributes_mutable().height = (float)layer->height;
                contour.polyline.append(best_polyline.points[first_point_extract_idx]);
                for (int32_t idx = first_point_idx; idx < poly.points.size(); idx++) {
                    contour.polyline.append(poly.points[idx]);
                }
                // Close the path so the whole contour is milled exactly once:
                //  - second_point_idx > first_point_idx: the forward leg plus the
                //    0..second_point_idx tail already covers every index.
                //  - wrap-around (second_point_idx <= first_point_idx): the forward
                //    leg alone misses second_point_idx+2 .. first_point_idx-1, so
                //    complete the loop back to the entry point instead. The old code
                //    re-appended the WHOLE polygon here, milling first..end twice.
                if (second_point_idx <= first_point_idx) {
                    for (int32_t idx = 0; idx < first_point_idx + 1; idx++) {
                        contour.polyline.append(poly.points[idx]);
                    }
                } else {
                    for (int32_t idx = 0; idx < second_point_idx + 1; idx++) {
                        contour.polyline.append(poly.points[idx]);
                    }
                }
                contour.polyline.append(best_polyline.points[second_point_extract_idx]);

                out_coll.append(std::move(contour));
                return;


            }
        }
        // No safe entry point could be established for this contour:
        //  - the secured entry zone is empty or trivial, or
        //  - no contour point lies within the cutter radius of the best entry point.
        // The old behavior fell back to starting at an arbitrary contour vertex and plunging the
        // cutter at full depth there - never generate that unsafe fallback. Skip the contour and
        // say so explicitly instead.
        BOOST_LOG_TRIVIAL(warning) << "Milling post-process: no safe entry point could be established for a contour"
            " at Z " << layer->print_z << " mm; the contour is skipped instead of plunging at an arbitrary point.";
        return;

    }

    ExtrusionEntityCollection MillingPostProcess::process(const Layer* layer)
    {
        if (!can_be_milled(layer)) return ExtrusionEntityCollection();

        const coord_t milling_diameter = scale_t(this->print_config.milling_diameter.get_at(0));

        ExPolygons milling_lines;
        size_t holes_before = 0;
        for (const Surface& surf : slices->surfaces) {
            holes_before += surf.expolygon.holes.size();
            ExPolygons surf_milling = offset_ex(surf.expolygon, double(milling_diameter / 2), ClipperLib::jtRound);
            for (const ExPolygon& expoly : surf_milling)
//                expoly.simplify(SCALED_RESOLUTION, &milling_lines); // should already be done
                milling_lines.push_back(expoly);
        }
        milling_lines = union_ex(milling_lines);

        // A hole narrower than the milling cutter disappears while offsetting the slice (the
        // cutter cannot fit inside): it gets no milling path. Say so instead of skipping silently.
        size_t holes_after = 0;
        for (const ExPolygon& ex_poly : milling_lines)
            holes_after += ex_poly.holes.size();
        if (holes_after < holes_before)
            BOOST_LOG_TRIVIAL(warning) << "Milling post-process: " << (holes_before - holes_after)
                << " hole contour(s) at Z " << layer->print_z << " mm are narrower than the milling cutter ("
                << this->print_config.milling_diameter.get_at(0) << " mm) and cannot be milled; they are skipped.";

        ExPolygons secured_points = offset_ex(milling_lines, double(milling_diameter / 3));
        ExPolygons entrypoints;
        for (const ExPolygon& expoly : secured_points)
//            expoly.simplify(SCALED_RESOLUTION, &entrypoints); // should already be done
            entrypoints.push_back(expoly);
        entrypoints = union_ex(entrypoints);
        Polygons entrypoints_poly;
        for (const ExPolygon& expoly : secured_points)
            append(entrypoints_poly,to_polygons(expoly));

        ExtrusionEntityCollection all_milling;
        for (ExPolygon &ex_poly : milling_lines) {
            Polylines good_entry_point = intersection_pl(offset(ex_poly.contour, milling_diameter / 4), entrypoints_poly);
            getExtrusionLoop(layer, ex_poly.contour, good_entry_point, all_milling);
            for (Polygon& hole : ex_poly.holes) {
                good_entry_point = intersection_pl(offset(hole, milling_diameter / 3), entrypoints_poly);
                getExtrusionLoop(layer, hole, good_entry_point, all_milling);
            }
        }

        return all_milling;
    }

    bool MillingPostProcess::can_be_milled(const Layer* layer) {
        double max_first_layer = 0;
        for (double diam : this->print_config.nozzle_diameter.get_values())
            max_first_layer = std::max(max_first_layer, this->config.milling_after_z.get_abs_value(this->object_config.first_layer_height.get_abs_value(diam)));
        return !this->print_config.milling_diameter.empty() && this->config.milling_post_process
            && layer->bottom_z() >= max_first_layer;
    }

    ExPolygons MillingPostProcess::get_unmillable_areas(const Layer* layer)
    {
        if (!can_be_milled(layer)) return ExPolygons();

        const coord_t milling_radius = scale_(this->print_config.milling_diameter.get_at(0)) / 2;

        ExPolygons milling_lines;
        ExPolygons surfaces;
        for (const Surface& surf : slices->surfaces) {
            ExPolygons surf_milling = offset_ex(surf.expolygon, milling_radius, ClipperLib::jtRound);
            for (const ExPolygon& expoly : surf_milling)
//                expoly.simplify(SCALED_RESOLUTION, &milling_lines); // should already be done
                milling_lines.push_back(expoly);
            surfaces.push_back(surf.expolygon);
        }
        union_safety_offset_ex(milling_lines);
        union_safety_offset_ex(surfaces);


        ExPolygons exact_unmillable_area = diff_ex(offset_ex(milling_lines, -milling_radius, ClipperLib::jtRound), surfaces, ApplySafetyOffset::Yes);
        if (exact_unmillable_area.empty())
            return exact_unmillable_area;

        //increae a bit the computed unmillable_area to be sure the mill will mill all the plastic
        coord_t safety_offset = milling_radius / 2;
        ExPolygons safe_umillable = diff_ex(offset_ex(exact_unmillable_area, safety_offset), surfaces, ApplySafetyOffset::Yes);
        ExPolygons safe_umillable_simplified;
        for (const ExPolygon& expoly : safe_umillable)
//            expoly.simplify(SCALED_RESOLUTION, &safe_umillable_simplified); // should already be done
            safe_umillable_simplified.push_back(expoly);
        return  union_safety_offset_ex(safe_umillable_simplified);
    }

}
