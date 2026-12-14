#include "race/race_course.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mcla::race {
namespace {

bool FiniteGate(const Gate& gate) {
    return std::isfinite(gate.x) && std::isfinite(gate.y) && std::isfinite(gate.z) &&
           std::isfinite(gate.radius);
}

float ClampRadius(float radius) {
    if (!std::isfinite(radius)) radius = 12.0f;
    return std::clamp(radius, kMinGateRadius, kMaxGateRadius);
}

const char* SkipSpace(const char* p) {
    while (*p == ' ' || *p == '\t' || *p == '\r') ++p;
    return p;
}

bool ParseFloat(const char*& p, float& out) {
    p = SkipSpace(p);
    if (*p == '\0' || *p == '\n') return false;
    char* end = nullptr;
    const float value = std::strtof(p, &end);
    if (end == p || !std::isfinite(value)) return false;
    out = value;
    p = end;
    return true;
}

void AppendFixed3(std::string& out, float value) {
    double magnitude = std::isfinite(value) ? std::fabs(static_cast<double>(value)) : 0.0;
    const bool negative = value < 0.0f && magnitude > 0.0;
    if (magnitude > 1.0e9) magnitude = 1.0e9;
    const unsigned long long milli = static_cast<unsigned long long>(magnitude * 1000.0 + 0.5);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%s%llu.%03llu", negative ? "-" : "",
                  milli / 1000ull, milli % 1000ull);
    out += buffer;
}

}

bool GatesSeparated(const Gate& a, const Gate& b, float minimumSpacing) {
    const float dx = a.x - b.x;
    const float dz = a.z - b.z;
    return (dx * dx + dz * dz) >= minimumSpacing * minimumSpacing;
}

bool AddGate(Course& course, float x, float y, float z, float radius) {
    Gate gate{x, y, z, ClampRadius(radius)};
    if (!FiniteGate(gate)) return false;
    if (course.gates.size() >= kMaxGates) return false;
    if (!course.gates.empty() && !GatesSeparated(gate, course.gates.back(), kMinGateSpacing))
        return false;
    course.gates.push_back(gate);
    course.bestValid = false;
    course.bestSeconds = 0.0;
    return true;
}

bool RemoveLastGate(Course& course) {
    if (course.gates.empty()) return false;
    course.gates.pop_back();
    course.bestValid = false;
    course.bestSeconds = 0.0;
    return true;
}

void ClearCourse(Course& course) {
    course.gates.clear();
    course.bestValid = false;
    course.bestSeconds = 0.0;
}

bool CourseStartable(const Course& course) {
    return course.gates.size() >= 2;
}

Crossing SweptGateCrossing(const Gate& gate,
                           float prevX, float prevZ,
                           float curX, float curZ,
                           float prevY, float curY,
                           float verticalTolerance) {
    Crossing result;
    if (!FiniteGate(gate)) return result;
    if (!std::isfinite(prevX) || !std::isfinite(prevZ) || !std::isfinite(curX) ||
        !std::isfinite(curZ) || !std::isfinite(prevY) || !std::isfinite(curY))
        return result;

    if (!std::isfinite(verticalTolerance) || verticalTolerance < 0.0f) return result;
    const double dx = static_cast<double>(curX) - prevX;
    const double dz = static_cast<double>(curZ) - prevZ;
    const double fx = static_cast<double>(prevX) - gate.x;
    const double fz = static_cast<double>(prevZ) - gate.z;
    const double radius = ClampRadius(gate.radius);
    const double a = dx * dx + dz * dz;
    const double c = fx * fx + fz * fz - radius * radius;
    double enter = 0.0;
    double exit = 1.0;
    if (a > 0.0) {
        const double b = fx * dx + fz * dz;
        const double discriminant = b * b - a * c;
        if (discriminant < 0.0) return result;
        const double root = std::sqrt(discriminant);
        enter = std::max(enter, (-b - root) / a);
        exit = std::min(exit, (-b + root) / a);
    } else if (c > 0.0) {
        return result;
    }

    const double y = static_cast<double>(prevY) - gate.y;
    const double dy = static_cast<double>(curY) - prevY;
    if (dy != 0.0) {
        const double boundA = (-verticalTolerance - y) / dy;
        const double boundB = (verticalTolerance - y) / dy;
        enter = std::max(enter, std::min(boundA, boundB));
        exit = std::min(exit, std::max(boundA, boundB));
    } else if (std::abs(y) > verticalTolerance) {
        return result;
    }
    if (enter > exit) return result;

    result.hit = true;
    result.segmentT = static_cast<float>(enter);
    result.distance = static_cast<float>(std::hypot(fx + dx * enter, fz + dz * enter));
    return result;
}

bool LoadCourseFile(const std::string& path, Course& out, std::string& error) {
    out = Course{};
    error.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open course file";
        return false;
    }

    std::string line;
    bool headerSeen = false;
    while (std::getline(in, line)) {
        const char* p = line.c_str();
        p = SkipSpace(p);
        if (*p == '\0' || *p == '#' || *p == ';') continue;

        char keyword[32] = {};
        int written = 0;
        while (*p != '\0' && *p != ' ' && *p != '\t' && written < 31) {
            keyword[written++] = *p++;
        }
        keyword[written] = '\0';

        if (std::strcmp(keyword, "MCLA_RACE_COURSE") == 0) {
            headerSeen = true;
            continue;
        }
        if (std::strcmp(keyword, "gate") == 0) {
            float x = 0.0f, y = 0.0f, z = 0.0f, radius = 12.0f;
            if (!ParseFloat(p, x) || !ParseFloat(p, y) || !ParseFloat(p, z)) {
                error = "malformed gate line";
                continue;
            }
            if (!ParseFloat(p, radius)) radius = 12.0f;
            Gate gate{x, y, z, ClampRadius(radius)};
            if (!FiniteGate(gate) || out.gates.size() >= kMaxGates) continue;
            if (!out.gates.empty() && !GatesSeparated(gate, out.gates.back(), kMinGateSpacing))
                continue;
            out.gates.push_back(gate);
            continue;
        }
        if (std::strcmp(keyword, "best") == 0) {
            float seconds = 0.0f;
            if (ParseFloat(p, seconds) && seconds > 0.0f) {
                out.bestValid = true;
                out.bestSeconds = seconds;
            }
            continue;
        }
    }

    if (!headerSeen && out.gates.empty()) {
        error = "no course data";
        return false;
    }
    return true;
}

bool SaveCourseFile(const std::string& path, const Course& course, std::string& error) {
    error.clear();
    const std::filesystem::path target(path);
    std::error_code ec;
    if (target.has_parent_path())
        std::filesystem::create_directories(target.parent_path(), ec);

    std::string text = "MCLA_RACE_COURSE 1\n";
    for (const Gate& gate : course.gates) {
        text += "gate ";
        AppendFixed3(text, gate.x);
        text += ' ';
        AppendFixed3(text, gate.y);
        text += ' ';
        AppendFixed3(text, gate.z);
        text += ' ';
        AppendFixed3(text, gate.radius);
        text += '\n';
    }
    if (course.bestValid && std::isfinite(course.bestSeconds) && course.bestSeconds > 0.0) {
        text += "best ";
        AppendFixed3(text, static_cast<float>(course.bestSeconds));
        text += '\n';
    }

    const std::filesystem::path temporary = target.string() + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open course file for writing";
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out.good()) {
            error = "course file write failed";
            return false;
        }
    }

    ec.clear();
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
    std::filesystem::rename(temporary, target, ec);
#endif
    if (ec) {
        error = "course file rename failed";
        std::filesystem::remove(temporary, ec);
        return false;
    }
    return true;
}

std::string FormatRaceTime(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) return "--:--.---";
    const unsigned long long totalMs =
        static_cast<unsigned long long>(seconds * 1000.0 + 0.5);
    const unsigned long long minutes = totalMs / 60000ull;
    const unsigned long long secs = (totalMs / 1000ull) % 60ull;
    const unsigned long long millis = totalMs % 1000ull;
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%llu:%02llu.%03llu", minutes, secs, millis);
    return buffer;
}

}
