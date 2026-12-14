#include "race/race_course.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

namespace {

int g_failures = 0;

void Check(bool condition, const char* name) {
    if (!condition) {
        std::printf("FAIL %s\n", name);
        ++g_failures;
    }
}

bool Near(double a, double b, double epsilon) {
    return std::fabs(a - b) <= epsilon;
}

}

int main() {
    using namespace mcla::race;

    {
        Gate gate{0.0f, 0.0f, 0.0f, 10.0f};
        const Crossing hit = SweptGateCrossing(gate, -30.0f, 0.0f, 30.0f, 0.0f, 0.0f, 0.0f, 30.0f);
        Check(hit.hit, "straight crossing hits");
        Check(Near(hit.segmentT, 1.0 / 3.0, 0.001), "straight crossing entry t");
        Check(Near(hit.distance, 10.0, 0.001), "straight crossing entry distance");
        const Crossing inside = SweptGateCrossing(gate, 0.0f, 0.0f, 30.0f, 0.0f, 0.0f, 0.0f, 30.0f);
        Check(inside.hit && Near(inside.segmentT, 0.0, 0.001) && Near(inside.distance, 0.0, 0.001),
              "starts inside exits");
        const Crossing enters = SweptGateCrossing(gate, -30.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 30.0f);
        Check(enters.hit && Near(enters.segmentT, 2.0 / 3.0, 0.001),
              "ends inside uses entry t");
    }
    {
        Gate gate{0.0f, 0.0f, 0.0f, 10.0f};
        Check(!SweptGateCrossing(gate, -30.0f, 20.0f, 30.0f, 20.0f, 0.0f, 0.0f, 30.0f).hit,
              "parallel miss");
        Check(SweptGateCrossing(gate, -30.0f, 9.9f, 30.0f, 9.9f, 0.0f, 0.0f, 30.0f).hit,
              "inside tangent hits");
        Check(!SweptGateCrossing(gate, -30.0f, 10.1f, 30.0f, 10.1f, 0.0f, 0.0f, 30.0f).hit,
              "outside tangent misses");
    }
    {
        Gate gate{0.0f, 0.0f, 0.0f, 10.0f};
        Check(SweptGateCrossing(gate, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 30.0f).hit,
              "stationary inside hits");
        Check(!SweptGateCrossing(gate, -30.0f, 0.0f, 30.0f, 0.0f, 100.0f, 100.0f, 30.0f).hit,
              "vertical rejection");
        const Crossing descends = SweptGateCrossing(gate, -15.0f, 0.0f, 5.0f, 0.0f,
                                                    20.0f, 0.0f, 5.0f);
        Check(descends.hit && Near(descends.segmentT, 0.75, 0.001),
              "height entry follows horizontal entry");
        Check(SweptGateCrossing(gate, -500.0f, 0.0f, 500.0f, 0.0f, 0.0f, 0.0f, 30.0f).hit,
              "fast swept segment hits");
    }
    {
        Course course;
        Check(!CourseStartable(course), "empty course not startable");
        Check(AddGate(course, 0.0f, 0.0f, 0.0f, 12.0f), "first gate added");
        Check(!AddGate(course, 5.0f, 0.0f, 0.0f, 12.0f), "close gate rejected");
        Check(AddGate(course, 40.0f, 0.0f, 0.0f, 200.0f), "far gate added");
        Check(course.gates.size() == 2, "two gates stored");
        Check(Near(course.gates[1].radius, kMaxGateRadius, 0.001), "radius clamp high");
        Check(CourseStartable(course), "two gates startable");
        course.bestValid = true;
        course.bestSeconds = 61.5;
        Check(RemoveLastGate(course), "remove last");
        Check(!course.bestValid, "best invalidated on remove");
        ClearCourse(course);
        Check(course.gates.empty(), "clear empties course");
    }
    {
        const std::filesystem::path path = "race_course_test_course.txt";
        Course course;
        AddGate(course, 12.345f, 6.5f, -78.9f, 12.0f);
        AddGate(course, 112.345f, 7.5f, -178.9f, 16.5f);
        AddGate(course, -212.5f, 8.25f, 318.75f, 9.0f);
        course.bestValid = true;
        course.bestSeconds = 83.421;
        std::string error;
        Check(SaveCourseFile(path.string(), course, error), "course saved");
        course.bestSeconds = 82.317;
        Check(SaveCourseFile(path.string(), course, error), "course replaced");
        Course loaded;
        Check(LoadCourseFile(path.string(), loaded, error), "course loaded");
        Check(loaded.gates.size() == 3, "roundtrip gate count");
        Check(loaded.bestValid && Near(loaded.bestSeconds, 82.317, 0.002), "roundtrip updated best");
        if (loaded.gates.size() == 3) {
            Check(Near(loaded.gates[0].x, 12.345, 0.002), "roundtrip x");
            Check(Near(loaded.gates[1].z, -178.9, 0.002), "roundtrip z");
            Check(Near(loaded.gates[2].radius, 9.0, 0.002), "roundtrip radius");
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    {
        const std::filesystem::path path = "race_course_test_tolerant.txt";
        {
            std::FILE* file = std::fopen(path.string().c_str(), "wb");
            Check(file != nullptr, "tolerant fixture opened");
            if (file) {
                const char* text =
                    "MCLA_RACE_COURSE 1\n"
                    "# comment\n"
                    "nonsense 1 2 3\n"
                    "gate 10.0 1.0 20.0 12.0\n"
                    "gate 11.0 1.0 20.0 12.0\n"
                    "best 42.5\n";
                std::fwrite(text, 1, std::char_traits<char>::length(text), file);
                std::fclose(file);
            }
        }
        Course loaded;
        std::string error;
        Check(LoadCourseFile(path.string(), loaded, error), "tolerant load");
        Check(loaded.gates.size() == 1, "tolerant skips close gate");
        Check(loaded.bestValid && Near(loaded.bestSeconds, 42.5, 0.001), "tolerant best");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    {
        Check(FormatRaceTime(83.421) == "1:23.421", "format minutes");
        Check(FormatRaceTime(0.0) == "0:00.000", "format zero");
        Check(FormatRaceTime(-1.0) == "--:--.---", "format invalid");
    }

    if (g_failures != 0) {
        std::printf("RACE-COURSE-TEST FAIL %d\n", g_failures);
        return 1;
    }
    std::printf("RACE-COURSE-TEST PASS\n");
    return 0;
}
