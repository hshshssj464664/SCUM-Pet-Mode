// Offline diagnostic dump.
//
// Written when UE4 resolution fails, so the structure of the process can be
// examined on a workstation instead of by iterating restart-by-restart against
// a live server.
#pragma once

#include <filesystem>

namespace pet::ue4 {

// Writes into `directory`:
//   module_data.bin  - the host module's writable sections (where an FNamePool
//                      static would live)
//   namesurvey.txt   - every 'None' in the address space whose two preceding
//                      bytes look like a name-entry header, with context
//   summary.txt      - sizes and notes
void WriteMemoryDump(const std::filesystem::path& directory);

}  // namespace pet::ue4
