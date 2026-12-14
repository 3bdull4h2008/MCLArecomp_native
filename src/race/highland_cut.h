#pragma once

#include <array>

#include "race_course.h"

namespace mcla::race {

inline constexpr char kHighlandCutName[] = "Highland Cut";
inline constexpr std::array<Gate, 6> kHighlandCut{{
    {764.999f, 19.760f, -820.612f, 10.0f},
    {727.963f, 20.884f, -832.769f, 10.0f},
    {685.109f, 20.795f, -870.506f, 10.0f},
    {654.731f, 21.793f, -917.425f, 10.0f},
    {670.530f, 22.359f, -978.166f, 10.0f},
    {673.330f, 22.725f, -1043.013f, 10.0f},
}};

}
