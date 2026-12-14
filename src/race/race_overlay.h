#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mcla::race::overlay {

struct Line {
    std::wstring text;
    uint8_t r = 235;
    uint8_t g = 238;
    uint8_t b = 242;
};

void Show(void* hostWindow, const std::wstring& title, const std::vector<Line>& lines);
void Hide();
void Shutdown();

}
