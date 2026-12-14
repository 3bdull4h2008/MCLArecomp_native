#pragma once
#include <functional>
#include <string>
namespace mcla::diag {
void NameThisThread(const char* name);
void RegisterGrowth(const char* name, std::function<std::string()> fn);
void StartDiagThreads();
}
