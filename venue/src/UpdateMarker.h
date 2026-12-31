#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace startimpl {

using namespace std;
namespace fs = std::filesystem;
struct StartOptions;
enum class UpdatePhase { Pulling, Building, Checking, Failed };
struct UpdateMarker {
    string binary;
    UpdatePhase phase = UpdatePhase::Failed;
    bool backup = false;
    optional<pair<uint64_t, int64_t>> before;
    string from, to;
};
enum class MarkerRead { None, Ok, Other, Unreadable };
MarkerRead readUpdateMarker(const fs::path& file, const string& binary, UpdateMarker& out);
bool writeUpdateMarker(const fs::path& file, const UpdateMarker& marker);
optional<pair<uint64_t, int64_t>> binaryStamp(const fs::path& binary);
enum class FoundBinary { Missing, Same, Changed };
FoundBinary foundBinary(const fs::path& binary, const optional<pair<uint64_t, int64_t>>& before);
enum class MarkerAction { None, Keep, PutBack, NoBackup, StartUnchecked };
MarkerAction markerAction(UpdatePhase phase, FoundBinary binary, bool backup);
// The file the update left to put back; empty when there is none.
fs::path updateBackup(const UpdateMarker& marker, const string& binary);
// The first launch of a start that found an unfinished first-run check, and
// whether that update left a backup.
enum class FirstLaunch { Normal, Unchecked, UncheckedBackup };

// The marker lock is a leaf. Callers release g_updateMutex before file work.
void useUpdateMarker(const fs::path& file, const string& binary);
bool setUpdateMarker(UpdateMarker marker);
void clearUpdateMarker();
void closeUpdateCheck();
void setUpdatePhase(UpdatePhase phase, bool backup);   // keeps the commits
void markUpdateFailed();
// Mark the restore as building, then failed on success; keep the marker on failure.
// The caller holds g_updateBinaryMutex and not g_updateMutex.
bool restoreUpdateBackup(const string& binary, string& reason);
FirstLaunch recoverUpdate(const StartOptions& opt, const fs::path& stateFolder);
int updateMarkerSelftest(const fs::path& root, const function<void(const string&, bool)>& expect);

} // namespace startimpl
