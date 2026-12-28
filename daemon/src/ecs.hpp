#pragma once
#include <switch.h>
#include <cstddef>
#include <cstdint>

namespace switchu::daemon {

void initializeExternalContentAllocator();
size_t getExternalContentAllocatorSize();
Result registerExternalContent(uint64_t program_id, const char* exefs_path);
Result unregisterExternalContent(uint64_t program_id);

}
