#pragma once
#include <cstdint>

namespace mcla::p0ring {
void NoteOpen(const char* path, uint32_t handle, uint32_t status, bool ok, uint32_t lr);
void NoteRead(const char* path, uint32_t handle, uint64_t off, uint32_t len, uint32_t got,
              uint32_t status, bool ok, uint32_t lr, uint32_t dst);
void NoteAlloc(uint32_t ret, uint32_t size, uint32_t lr);
void NoteDesc(uint32_t va);
void Dump(const char* why);
}
