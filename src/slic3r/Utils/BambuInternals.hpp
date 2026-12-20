///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_BambuInternals_hpp_
#define slic3r_BambuInternals_hpp_

#include <cstddef>
#include <string>

#include <boost/filesystem/path.hpp>
#include <boost/property_tree/ptree_fwd.hpp>

namespace Slic3r {

// Pure helper functions of the Bambu (LAN) print host, shared with the
// host unit tests (tests/slic3rutils/slic3r_printhost_tests.cpp). They are
// defined in Bambu.cpp; the Bambu class itself pulls them in with a
// using-directive, so the product code is unchanged apart from the namespace.
namespace BambuInternals {

std::string json_escape(const std::string &s);
std::string json_str(const std::string &s);
// Extracts the "print"/"info" sub-object of a report payload; false on junk.
bool parse_report(const std::string &payload, const std::string &section, boost::property_tree::ptree &out);
std::string to_lower_ascii(std::string s);
std::string md5_hex_lower(const void *data, size_t len);
std::string md5_hex_lower_file(const boost::filesystem::path &path);
// Plate gcode location inside a .3mf project (param + md5 for print.project_file).
bool plate_gcode_from_3mf(const boost::filesystem::path &path, std::string &param, std::string &md5);
std::string sanitize_serial(const std::string &s);
std::string serial_from_topic(const std::string &topic);

} // namespace BambuInternals

} // namespace Slic3r

#endif // slic3r_BambuInternals_hpp_
