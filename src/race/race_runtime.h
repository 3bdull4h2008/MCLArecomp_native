#pragma once

#include <filesystem>

namespace mcla::race {

enum class Command {
    AddGate,
    RemoveLastGate,
    ClearCourse,
    StartOrRestart,
    ToggleOverlay
};

void Configure(const std::filesystem::path& cacheRoot);
void OnCommand(Command command);
void Tick(void* hostWindow);
void Shutdown();

}
