#include <catch2/catch.hpp>

#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"

using namespace Slic3r;

TEST_CASE("ConfigSubstitutions sort and dedup with unknown keys", "[Config]") {
    ConfigSubstitutionContext ctxt(ForwardCompatibilitySubstitutionRule::Enable);
    ctxt.emplace(std::string("foo"), std::string("1"));
    ctxt.emplace(std::string("bar"), std::string("1")); // same old_value as "foo", must not be deduped against it
    ctxt.emplace(std::string("foo"), std::string("1")); // exact duplicate
    ctxt.emplace(std::string("foo"), std::string("2")); // same key, different value
    REQUIRE_NOTHROW(ctxt.sort_and_remove_duplicates());
    const ConfigSubstitutions &subs = ctxt.get();
    REQUIRE(subs.size() == 3);
    CHECK(subs[0].opt_def == nullptr);
    CHECK(subs[0].old_name == "bar");
    CHECK(subs[0].old_value == "1");
    CHECK(subs[1].opt_def == nullptr);
    CHECK(subs[1].old_name == "foo");
    CHECK(subs[1].old_value == "1");
    CHECK(subs[2].opt_def == nullptr);
    CHECK(subs[2].old_name == "foo");
    CHECK(subs[2].old_value == "2");
}

SCENARIO("Reading 3mf with unknown object config metadata keys", "[3mf]") {
    GIVEN("a 3mf whose object metadata contains keys not registered in this version") {
        std::string path = std::string(TEST_DATA_DIR) + "/test_3mf/unknown_object_config_key.3mf";
        DynamicPrintConfig config;
        ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
        WHEN("model is loaded through Model::read_from_file") {
            Model model;
            REQUIRE_NOTHROW(model = Model::read_from_file(path, &config, &ctxt, Model::LoadAttribute::AddDefaultInstances));
            THEN("load succeeds and unknown keys are reported as substitutions, sorted, without crashing") {
                REQUIRE(!model.objects.empty());
                const ConfigSubstitutions &subs = ctxt.get();
                REQUIRE(subs.size() == 2);
                CHECK(subs[0].opt_def == nullptr);
                CHECK(subs[0].old_name == "bar");
                CHECK(subs[0].old_value == "2");
                CHECK(subs[1].opt_def == nullptr);
                CHECK(subs[1].old_name == "foo");
                CHECK(subs[1].old_value == "1");
            }
        }
    }
}
