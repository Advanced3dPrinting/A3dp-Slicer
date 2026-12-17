#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/VerdictMachine.hpp"

using namespace Slic3r::ai;

namespace {

FrameVerdict flagged(int cls = 0, float conf = 0.9f)
{
    FrameVerdict v;
    v.kind = FrameKind::Flagged;
    v.cls = cls;
    v.conf = conf;
    return v;
}

FrameVerdict clean()
{
    return FrameVerdict();
}

FrameVerdict unavailable()
{
    FrameVerdict v;
    v.kind = FrameKind::Unavailable;
    v.reason = "snapshot_failed";
    return v;
}

YoloDetection det(int cls, float conf)
{
    YoloDetection d;
    d.cls = cls;
    d.conf = conf;
    return d;
}

} // namespace

TEST_CASE("VerdictMachine: 3 consecutive flagged frames produce exactly one alert", "[ai][verdict]")
{
    VerdictMachine vm;
    double t = 1000.0;
    REQUIRE_FALSE(vm.update(flagged(), t).alert);
    REQUIRE_FALSE(vm.update(flagged(), t + 10.0).alert);
    AlertDecision d = vm.update(flagged(), t + 20.0);
    REQUIRE(d.alert);
    REQUIRE_FALSE(d.re_alert);
    REQUIRE(d.reason == "alert_consecutive");
    REQUIRE(d.consecutive_bad == 3);
    REQUIRE(d.cls == 0);
    REQUIRE(d.conf == Approx(0.9f));
    REQUIRE(vm.incident_open());

    // Further flagged frames inside the cooldown do not alert again.
    REQUIRE_FALSE(vm.update(flagged(), t + 30.0).alert);
    REQUIRE_FALSE(vm.update(flagged(), t + 40.0).alert);
    REQUIRE(vm.incident_open());
}

TEST_CASE("VerdictMachine: clean frame resets the consecutive counter", "[ai][verdict]")
{
    VerdictMachine vm;
    double t = 0.0;
    REQUIRE_FALSE(vm.update(flagged(), t).alert);
    REQUIRE_FALSE(vm.update(flagged(), t + 10.0).alert);
    const AlertDecision c = vm.update(clean(), t + 20.0);
    REQUIRE_FALSE(c.alert);
    REQUIRE(vm.consecutive_bad() == 0);
    // Two more flagged frames: 2 < 3, no alert.
    REQUIRE_FALSE(vm.update(flagged(), t + 30.0).alert);
    REQUIRE_FALSE(vm.update(flagged(), t + 40.0).alert);
    REQUIRE_FALSE(vm.incident_open());
    // Third in the new streak alerts.
    REQUIRE(vm.update(flagged(), t + 50.0).alert);
}

TEST_CASE("VerdictMachine: alternating flagged/clean never alerts", "[ai][verdict]")
{
    VerdictMachine vm;
    double t = 0.0;
    for (int i = 0; i < 20; ++i) {
        REQUIRE_FALSE(vm.update(flagged(), t).alert);
        REQUIRE_FALSE(vm.update(clean(), t + 10.0).alert);
        t += 20.0;
    }
    REQUIRE_FALSE(vm.incident_open());
}

TEST_CASE("VerdictMachine: re-alert only after the cooldown, incident closes after 3 clean frames", "[ai][verdict]")
{
    VerdictConfig cfg;
    cfg.realert_min_s = 1800.0;
    VerdictMachine vm(cfg);
    double t = 0.0;
    vm.update(flagged(), t);
    vm.update(flagged(), t + 10.0);
    REQUIRE(vm.update(flagged(), t + 20.0).alert); // alert at t=20, incident open
    REQUIRE(vm.incident_open());

    // Inside cooldown (strictly > 1800 s): no re-alert.
    REQUIRE_FALSE(vm.update(flagged(), t + 20.0 + 1799.0).alert);
    // Still flagged, past cooldown -> re-alert.
    AlertDecision d = vm.update(flagged(), t + 20.0 + 1801.0);
    REQUIRE(d.alert);
    REQUIRE(d.re_alert);
    REQUIRE(d.reason == "realert_cooldown");
    // Cooldown restarts from the re-alert time.
    REQUIRE_FALSE(vm.update(flagged(), t + 20.0 + 1801.0 + 100.0).alert);

    // Clean frames: incident stays open for 2 clean frames, closes on the 3rd.
    REQUIRE_FALSE(vm.update(clean(), 5000.0).incident_closed);
    REQUIRE(vm.incident_open());
    REQUIRE_FALSE(vm.update(clean(), 5010.0).incident_closed);
    REQUIRE(vm.incident_open());
    AlertDecision closed = vm.update(clean(), 5020.0);
    REQUIRE(closed.incident_closed);
    REQUIRE_FALSE(closed.alert);
    REQUIRE_FALSE(vm.incident_open());

    // New incident: 3 flagged frames alert immediately (fresh alert, not re-alert).
    vm.update(flagged(), 6000.0);
    vm.update(flagged(), 6010.0);
    AlertDecision fresh = vm.update(flagged(), 6020.0);
    REQUIRE(fresh.alert);
    REQUIRE_FALSE(fresh.re_alert);
    REQUIRE(fresh.reason == "alert_consecutive");
}

TEST_CASE("VerdictMachine: fail-open on unavailable frames", "[ai][verdict]")
{
    VerdictMachine vm;
    double t = 0.0;
    // Unavailable frames alone never alert, even forever.
    for (int i = 0; i < 10; ++i)
        REQUIRE_FALSE(vm.update(unavailable(), t + i * 10.0).alert);
    REQUIRE_FALSE(vm.incident_open());

    // Flagged, flagged, unavailable, flagged, flagged -> no alert (failure breaks the streak).
    REQUIRE_FALSE(vm.update(flagged(), 100.0).alert);
    REQUIRE_FALSE(vm.update(flagged(), 110.0).alert);
    AlertDecision u = vm.update(unavailable(), 120.0);
    REQUIRE_FALSE(u.alert);
    REQUIRE(u.reason == "fail_open_unavailable");
    REQUIRE(vm.consecutive_bad() == 0);
    REQUIRE_FALSE(vm.update(flagged(), 130.0).alert);
    REQUIRE_FALSE(vm.update(flagged(), 140.0).alert);

    // Missing config: alert_consecutive=0 is clamped to 1 rather than alerting on every frame.
    VerdictConfig cfg;
    cfg.alert_consecutive = 0;
    VerdictMachine one(cfg);
    REQUIRE(one.update(flagged(), 0.0).alert);
}

TEST_CASE("VerdictMachine: stale verdict helper uses > 300 s", "[ai][verdict]")
{
    REQUIRE_FALSE(VerdictMachine::is_stale(1000.0, 1300.0));
    REQUIRE(VerdictMachine::is_stale(1000.0, 1300.001));
    REQUIRE_FALSE(VerdictMachine::is_stale(1000.0, 1000.0));
}

TEST_CASE("classify_detections: best alarm-class detection wins", "[ai][verdict]")
{
    const std::vector<int> alarm = {0}; // spaghetti only (Pi deploy)

    // Empty / below threshold -> Clean.
    REQUIRE(classify_detections({}, 0.30f, alarm).kind == FrameKind::Clean);
    REQUIRE(classify_detections({det(0, 0.29f)}, 0.30f, alarm).kind == FrameKind::Clean);
    REQUIRE(classify_detections({det(0, 0.30f)}, 0.30f, alarm).kind == FrameKind::Clean); // strict >

    // Alarm class above threshold -> Flagged with class + conf.
    FrameVerdict v = classify_detections({det(0, 0.94f), det(1, 0.82f)}, 0.30f, alarm);
    REQUIRE(v.kind == FrameKind::Flagged);
    REQUIRE(v.cls == 0);
    REQUIRE(v.conf == Approx(0.94f));

    // Best detection is a non-alarm class -> Clean, matching the Python reference
    // (best = max conf det; is_alarm checks only that class).
    FrameVerdict non = classify_detections({det(1, 0.90f), det(0, 0.50f)}, 0.30f, alarm);
    REQUIRE(non.kind == FrameKind::Clean);
    REQUIRE(non.reason == "non_alarm_class");

    // Empty alarm_classes = any class alarms.
    FrameVerdict any = classify_detections({det(2, 0.6f)}, 0.30f, {});
    REQUIRE(any.kind == FrameKind::Flagged);
    REQUIRE(any.cls == 2);

    // All three classes can be configured.
    FrameVerdict zits = classify_detections({det(2, 0.6f)}, 0.30f, {0, 1, 2});
    REQUIRE(zits.kind == FrameKind::Flagged);
}

TEST_CASE("VerdictMachine: reset clears incident state", "[ai][verdict]")
{
    VerdictMachine vm;
    vm.update(flagged(), 0.0);
    vm.update(flagged(), 10.0);
    REQUIRE(vm.update(flagged(), 20.0).alert);
    REQUIRE(vm.incident_open());
    vm.reset();
    REQUIRE_FALSE(vm.incident_open());
    REQUIRE(vm.consecutive_bad() == 0);
    REQUIRE_FALSE(vm.update(flagged(), 30.0).alert);
    REQUIRE_FALSE(vm.update(flagged(), 40.0).alert);
    REQUIRE(vm.update(flagged(), 50.0).alert);
}
