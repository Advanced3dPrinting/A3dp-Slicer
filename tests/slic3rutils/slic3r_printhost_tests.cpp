///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
// Offline unit tests for the Bambu (LAN) and Snapmaker U1 print hosts.
//
// Network-facing behaviour is exercised against a tiny in-process mock
// Moonraker HTTP server on the loopback interface; the Bambu host is checked
// only on its pure helpers and on graceful failure against a closed port (a
// full mock would need an FTPS-with-implicit-TLS plus MQTT-over-TLS stack).

#include "catch2/catch.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/Utils/Bambu.hpp"
#include "slic3r/Utils/BambuInternals.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/Snapmaker.hpp"

using namespace Slic3r;
namespace fs  = boost::filesystem;
namespace pt  = boost::property_tree;

// ---------------------------------------------------------------------------
// Minimal blocking HTTP server mock (loopback only, one request at a time).
// ---------------------------------------------------------------------------

class MockHttpServer
{
public:
    // Returns the HTTP status for a request; fills the response body.
    std::function<int(const std::string &method, const std::string &path, std::string &body)> responder;
    std::vector<std::pair<std::string, std::string>> requests; // (method, path)

    bool start()
    {
        m_listen = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listen < 0)
            return false;
        int one = 1;
        ::setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr {};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0;
        if (::bind(m_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
            return false;
        socklen_t len = sizeof(addr);
        if (::getsockname(m_listen, reinterpret_cast<sockaddr *>(&addr), &len) < 0)
            return false;
        m_port = ntohs(addr.sin_port);
        if (::listen(m_listen, 8) < 0)
            return false;
        m_running = true;
        m_thread  = std::thread([this] { accept_loop(); });
        return true;
    }

    void stop()
    {
        if (! m_running.exchange(false))
            return;
        ::shutdown(m_listen, SHUT_RDWR);
        ::close(m_listen);
        if (m_thread.joinable())
            m_thread.join();
    }

    int port() const { return m_port; }

    ~MockHttpServer() { stop(); }

private:
    void accept_loop()
    {
        while (m_running) {
            sockaddr_in peer {};
            socklen_t   plen = sizeof(peer);
            int         conn = ::accept(m_listen, reinterpret_cast<sockaddr *>(&peer), &plen);
            if (conn < 0) {
                if (! m_running)
                    return;
                continue;
            }
            handle(conn);
            ::close(conn);
        }
    }

    void handle(int conn)
    {
        std::string data;
        char        buf[8192];
        size_t      header_end = std::string::npos;
        while ((header_end = data.find("\r\n\r\n")) == std::string::npos) {
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0)
                return;
            data.append(buf, size_t(n));
        }
        const std::string headers = data.substr(0, header_end);
        std::istringstream ls(headers);
        std::string        method, path, version;
        ls >> method >> path >> version;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            requests.emplace_back(method, path);
        }

        size_t content_length = 0;
        bool   expect100      = false;
        {
            std::istringstream hs(headers);
            std::string        line;
            while (std::getline(hs, line)) {
                std::string lower;
                lower.reserve(line.size());
                for (char c : line)
                    lower.push_back(char(std::tolower(unsigned char(c))));
                if (lower.rfind("content-length:", 0) == 0)
                    content_length = size_t(std::strtoull(line.c_str() + 15, nullptr, 10));
                if (lower.rfind("expect:", 0) == 0 && lower.find("100-continue") != std::string::npos)
                    expect100 = true;
            }
        }
        if (expect100) {
            const char go[] = "HTTP/1.1 100 Continue\r\n\r\n";
            ::send(conn, go, sizeof(go) - 1, 0);
        }
        const size_t body_start = header_end + 4;
        while (data.size() < body_start + content_length) {
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0)
                break;
            data.append(buf, size_t(n));
        }

        std::string body;
        int         status = 200;
        if (responder)
            status = responder(method, path, body);
        else
            body = "{}";
        std::ostringstream out;
        out << "HTTP/1.1 " << status << " Mock\r\n"
            << "Content-Type: application/json\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << body;
        const std::string resp = out.str();
        ::send(conn, resp.data(), resp.size(), 0);
    }

    int                  m_port  = 0;
    int                  m_listen = -1;
    std::atomic<bool>    m_running { false };
    std::thread          m_thread;
    std::mutex           m_mutex;
};

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

static fs::path temp_file(const std::string &name)
{
    std::ostringstream os;
    os << "/tmp/a3dp_printhost_test_" << ::getpid() << "_" << name;
    return os.str();
}

static DynamicPrintConfig host_config(const std::string &host_port)
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("print_host", new ConfigOptionString(host_port));
    cfg.set_key_value("printhost_apikey", new ConfigOptionString("access-code"));
    cfg.set_key_value("printhost_serial", new ConfigOptionString(""));
    cfg.set_key_value("printhost_cafile", new ConfigOptionString(""));
    cfg.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));
    return cfg;
}

// Two user-selectable filament presets, loaded through the same code path the
// app uses for config bundles (no files written into a user profile).
static PresetBundle filament_bundle()
{
    const std::string ini =
        "[filament:TestVendor PLA]\n"
        "filament_type = PLA\n"
        "filament_vendor = TestVendor\n"
        "filament_colour = #ff0000\n"
        "\n"
        "[filament:Generic PETG]\n"
        "filament_type = PETG\n"
        "filament_vendor = Generic\n"
        "filament_colour = #111111\n";
    const fs::path path = temp_file("bundle.ini");
    {
        boost::nowide::ofstream out(path.string());
        out << ini;
    }
    pt::ptree tree;
    {
        std::istringstream iss(ini);
        pt::read_ini(iss, tree);
    }
    PresetBundle bundle;
    bundle.load_config_file_config_bundle_dont_save(path.string(), tree, ForwardCompatibilitySubstitutionRule::Disable);
    return bundle;
}

// Four-slot U1 status: slots 0/1 loaded, 2/3 empty.
static const char *SLOTS_JSON =
    "{\"result\": {\"status\": {"
    "\"print_task_config\": {"
    "\"filament_exist\": [\"1\", \"1\", \"0\", \"0\"],"
    "\"filament_type\": [\"PLA\", \"PETG\", \"PLA\", \"PLA\"],"
    "\"filament_sub_type\": [\"\", \"CF\", \"\", \"\"],"
    "\"filament_color_rgba\": [\"#FF0000FF\", \"#111111FF\", \"\", \"\"],"
    "\"filament_vendor\": [\"TestVendor\", \"TestVendor\", \"\", \"\"],"
    "\"filament_sku\": [\"SKU-1\", \"SKU-2\", \"\", \"\"]},"
    "\"filament_detect\": {\"info\": ["
    "{\"BED_TEMP\": 60, \"HOTEND_MAX_TEMP\": 240}, {}, {}, {}]}}}}";

// ---------------------------------------------------------------------------
// Bambu pure helpers
// ---------------------------------------------------------------------------

TEST_CASE("Bambu helper functions: md5, serial and topic parsing", "[Bambu]") {
    using namespace BambuInternals;

    REQUIRE(md5_hex_lower("abc", 3) == "900150983cd24fb0d6963f7d28e17f72");
    REQUIRE(md5_hex_lower("", 0) == "d41d8cd98f00b204e9800998ecf8427e");

    REQUIRE(sanitize_serial(" 00-9a b! ") == "009AB");
    REQUIRE(sanitize_serial("") == "");

    REQUIRE(serial_from_topic("device/AC1234567/report") == "AC1234567");
    REQUIRE(serial_from_topic("device/AC1234567") == "");
    REQUIRE(serial_from_topic("device//report") == "");
    REQUIRE(serial_from_topic("notdevice/AC/report") == "");

    pt::ptree report;
    REQUIRE(parse_report("{\"print\": {\"gcode_state\": \"IDLE\"}}", "print", report));
    REQUIRE(report.get<std::string>("gcode_state") == "IDLE");
    REQUIRE_FALSE(parse_report("not json at all", "print", report));
    REQUIRE_FALSE(parse_report("{\"other\": {}}", "print", report));
}

TEST_CASE("Bambu: plate gcode location inside a .3mf project", "[Bambu]") {
    using namespace BambuInternals;

    const std::string gcode = "; plate gcode payload\nG28\nM104 S200\n";
    const std::string md5   = md5_hex_lower(gcode.data(), gcode.size());

    // 1) md5 sidecar entry as written by Bambu Studio wins.
    {
        const fs::path path = temp_file("project_md5.3mf");
        mz_zip_archive zip {};
        REQUIRE(open_zip_writer(&zip, path.string()));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/plate_1.gcode", gcode.data(), gcode.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/plate_1.gcode.md5", md5.data(), md5.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/plate_2.gcode", "x", 1, MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        close_zip_writer(&zip);

        std::string param, out_md5;
        REQUIRE(plate_gcode_from_3mf(path, param, out_md5));
        REQUIRE(param == "Metadata/plate_1.gcode");
        REQUIRE(out_md5 == md5);
        ::unlink(path.string().c_str());
    }

    // 2) No sidecar: the md5 is computed from the archive content.
    {
        const fs::path path = temp_file("project_nomd5.3mf");
        mz_zip_archive zip {};
        REQUIRE(open_zip_writer(&zip, path.string()));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/plate_1.gcode", gcode.data(), gcode.size(), MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        close_zip_writer(&zip);

        std::string param, out_md5;
        REQUIRE(plate_gcode_from_3mf(path, param, out_md5));
        REQUIRE(param == "Metadata/plate_1.gcode");
        REQUIRE(out_md5 == md5);
        ::unlink(path.string().c_str());
    }

    // 3) Not a project with a plate gcode: refused.
    {
        const fs::path path = temp_file("project_empty.3mf");
        mz_zip_archive zip {};
        REQUIRE(open_zip_writer(&zip, path.string()));
        REQUIRE(mz_zip_writer_add_mem(&zip, "Metadata/model_settings.config", "<x/>", 5, MZ_DEFAULT_COMPRESSION));
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        close_zip_writer(&zip);

        std::string param, out_md5;
        REQUIRE_FALSE(plate_gcode_from_3mf(path, param, out_md5));
        ::unlink(path.string().c_str());
    }
}

TEST_CASE("Bambu: test() and upload() fail closed on an unreachable printer", "[Bambu]") {
    DynamicPrintConfig cfg = host_config("127.0.0.1");
    Bambu host(&cfg);

    wxString msg;
    REQUIRE_FALSE(host.test(msg));
    // The FTP upload channel is checked first and its failure is reported.
    REQUIRE(msg.find("FTP upload channel (port 990)") != wxString::npos);

    const fs::path gcode_path = temp_file("upload.gcode");
    {
        boost::nowide::ofstream out(gcode_path.string());
        out << "; test gcode\nG28\n";
    }

    PrintHostUpload upload;
    upload.source_path = gcode_path;
    upload.upload_path = "cache/upload.gcode";
    upload.post_action = PrintHostPostUploadAction::None;

    bool   error_called = false;
    wxString error_msg;
    const bool res = host.upload(std::move(upload),
        [](Http::Progress, bool &) {}, // progress
        [&](wxString err) { error_called = true; error_msg = err; }, // error
        [](wxString, wxString) {});    // info
    REQUIRE_FALSE(res);
    REQUIRE(error_called);
    REQUIRE_FALSE(error_msg.empty());
    ::unlink(gcode_path.string().c_str());
}

// ---------------------------------------------------------------------------
// Snapmaker U1
// ---------------------------------------------------------------------------

namespace {
struct U1ForTest : public SnapmakerU1 {
    using SnapmakerU1::SnapmakerU1;
    static bool firmware_gate(const std::string &version) { return firmware_supports_print_options(version); }
};
} // namespace

TEST_CASE("Snapmaker U1 firmware version gate", "[SnapmakerU1]") {
    REQUIRE_FALSE(U1ForTest::firmware_gate(""));
    REQUIRE_FALSE(U1ForTest::firmware_gate("garbage"));
    REQUIRE_FALSE(U1ForTest::firmware_gate("1.2.9"));
    REQUIRE_FALSE(U1ForTest::firmware_gate("v1.2.11"));
    REQUIRE(U1ForTest::firmware_gate("1.3"));
    REQUIRE(U1ForTest::firmware_gate("1.3.0"));
    REQUIRE(U1ForTest::firmware_gate("v1.3.2"));
    REQUIRE(U1ForTest::firmware_gate("2.0.1"));
}

TEST_CASE("Snapmaker U1: test() and upload() against a mock Moonraker", "[SnapmakerU1]") {
    MockHttpServer mock;
    REQUIRE(mock.start());
    mock.responder = [](const std::string &method, const std::string &path, std::string &body) -> int {
        if (method == "GET" && path.rfind("/server/info", 0) == 0) {
            body = "{\"result\": {\"moonraker_version\": \"1.2.0\"}}";
            return 200;
        }
        if (method == "POST" && path.rfind("/server/files/upload", 0) == 0) {
            body = "{\"result\": \"ok\"}";
            return 201;
        }
        body = "{}";
        return 200;
    };

    DynamicPrintConfig cfg = host_config("127.0.0.1:" + std::to_string(mock.port()));
    SnapmakerU1 host(&cfg);

    wxString msg;
    REQUIRE(host.test(msg));
    REQUIRE(msg.find("Snapmaker") != wxString::npos); // U1 test-ok message names the printer

    // Old firmware: StartPrint falls back to the plain Moonraker upload path.
    const fs::path gcode_path = temp_file("u1_upload.gcode");
    {
        boost::nowide::ofstream out(gcode_path.string());
        out << "; u1 test gcode\nG28\n";
    }
    PrintHostUpload upload;
    upload.source_path = gcode_path;
    upload.upload_path = "u1_upload.gcode";
    upload.post_action = PrintHostPostUploadAction::StartPrint;

    wxString  error_msg;
    const bool res = host.upload(std::move(upload),
        [](Http::Progress, bool &) {},
        [&](wxString err) { error_msg = err; },
        [](wxString, wxString) {});
    REQUIRE(res);
    REQUIRE(error_msg.empty());

    bool saw_info_query = false, saw_upload = false;
    for (const auto &req : mock.requests) {
        if (req.first == "GET" && req.second.rfind("/server/info", 0) == 0)
            saw_info_query = true;
        if (req.first == "POST" && req.second.rfind("/server/files/upload", 0) == 0)
            saw_upload = true;
    }
    REQUIRE(saw_info_query);
    REQUIRE(saw_upload);
    ::unlink(gcode_path.string().c_str());
    mock.stop();
}

TEST_CASE("Snapmaker U1: filament slot fetch and preset matching against a mock Moonraker", "[SnapmakerU1]") {
    MockHttpServer mock;
    REQUIRE(mock.start());
    mock.responder = [](const std::string &method, const std::string &path, std::string &body) -> int {
        if (method == "GET" && path.rfind("/printer/objects/query", 0) == 0) {
            body = SLOTS_JSON;
            return 200;
        }
        body = "{}";
        return 200;
    };

    DynamicPrintConfig cfg = host_config("127.0.0.1:" + std::to_string(mock.port()));
    SnapmakerU1 host(&cfg);

    PresetBundle bundle = filament_bundle();
    std::vector<FilamentSlot> slots;
    wxString error;
    REQUIRE(host.get_filament_slots(slots, error, &bundle, "Snapmaker U1"));
    REQUIRE(error.empty());
    REQUIRE(slots.size() == 4);

    REQUIRE(slots[0].tool == 0);
    REQUIRE(slots[0].loaded);
    REQUIRE(slots[0].type == "PLA");
    REQUIRE(slots[0].vendor == "TestVendor");
    REQUIRE(slots[0].sku == "SKU-1");
    REQUIRE(slots[0].bed_temp == 60);
    REQUIRE(slots[0].nozzle_temp_max == 240);
    REQUIRE(slots[0].matched_preset == "TestVendor PLA");

    REQUIRE(slots[1].loaded);
    REQUIRE(slots[1].type == "PETG-CF"); // type + normalized fibre sub type
    // No vendor match, no direct type match -> base-type fallback finds the
    // Generic PETG preset.
    REQUIRE(slots[1].matched_preset == "Generic PETG");

    REQUIRE_FALSE(slots[2].loaded);
    REQUIRE_FALSE(slots[3].loaded);
    REQUIRE(slots[2].matched_preset.empty());
    REQUIRE(slots[3].matched_preset.empty());

    mock.stop();
}

TEST_CASE("Snapmaker U1: slot fetch and error handling fail closed", "[SnapmakerU1]") {
    // 1) HTTP error: reported, no exception, no slots.
    {
        MockHttpServer mock;
        REQUIRE(mock.start());
        mock.responder = [](const std::string &, const std::string &, std::string &body) -> int {
            body = "{\"error\": \"broken\"}";
            return 500;
        };
        DynamicPrintConfig cfg = host_config("127.0.0.1:" + std::to_string(mock.port()));
        SnapmakerU1 host(&cfg);
        std::vector<FilamentSlot> slots;
        wxString error;
        REQUIRE_FALSE(host.get_filament_slots(slots, error, nullptr));
        REQUIRE(slots.empty());
        REQUIRE_FALSE(error.empty());
        mock.stop();
    }

    // 2) Garbage payload: reported as a parse failure.
    {
        MockHttpServer mock;
        REQUIRE(mock.start());
        mock.responder = [](const std::string &, const std::string &, std::string &body) -> int {
            body = "<html>not json</html>";
            return 200;
        };
        DynamicPrintConfig cfg = host_config("127.0.0.1:" + std::to_string(mock.port()));
        SnapmakerU1 host(&cfg);
        std::vector<FilamentSlot> slots;
        wxString error;
        REQUIRE_FALSE(host.get_filament_slots(slots, error, nullptr));
        REQUIRE_FALSE(error.empty());
        mock.stop();
    }

    // 3) Not a U1 (no print_task_config): explicit error message.
    {
        MockHttpServer mock;
        REQUIRE(mock.start());
        mock.responder = [](const std::string &, const std::string &, std::string &body) -> int {
            body = "{\"result\": {\"status\": {\"print_realtime\": {}}}}";
            return 200;
        };
        DynamicPrintConfig cfg = host_config("127.0.0.1:" + std::to_string(mock.port()));
        SnapmakerU1 host(&cfg);
        std::vector<FilamentSlot> slots;
        wxString error;
        REQUIRE_FALSE(host.get_filament_slots(slots, error, nullptr));
        REQUIRE(error.find("print_task_config") != wxString::npos);
        mock.stop();
    }

    // 4) Unreachable host: no exception escapes (47c2700335 regression guard).
    {
        DynamicPrintConfig cfg = host_config("127.0.0.1:1");
        SnapmakerU1 host(&cfg);
        wxString test_msg;
        REQUIRE_FALSE(host.test(test_msg));
        std::vector<FilamentSlot> slots;
        wxString error;
        REQUIRE_FALSE(host.get_filament_slots(slots, error, nullptr));
        REQUIRE_FALSE(error.empty());
    }
}
