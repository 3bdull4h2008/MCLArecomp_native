#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace mcla::race {

constexpr std::size_t kMaxGates = 64;
constexpr float kMinGateSpacing = 10.0f;
constexpr float kMinGateRadius = 4.0f;
constexpr float kMaxGateRadius = 40.0f;

struct Gate {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float radius = 12.0f;
};

struct Course {
    std::vector<Gate> gates;
    bool bestValid = false;
    double bestSeconds = 0.0;
};

struct Crossing {
    bool hit = false;
    float segmentT = 0.0f;
    float distance = 0.0f;
};

bool AddGate(Course& course, float x, float y, float z, float radius);
bool RemoveLastGate(Course& course);
void ClearCourse(Course& course);
bool CourseStartable(const Course& course);
bool GatesSeparated(const Gate& a, const Gate& b, float minimumSpacing);

Crossing SweptGateCrossing(const Gate& gate,
                           float prevX, float prevZ,
                           float curX, float curZ,
                           float prevY, float curY,
                           float verticalTolerance);

bool LoadCourseFile(const std::string& path, Course& out, std::string& error);
bool SaveCourseFile(const std::string& path, const Course& course, std::string& error);

std::string FormatRaceTime(double seconds);

}
